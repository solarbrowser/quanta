/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "quanta/parser/ScriptCache.h"
#include "quanta/parser/NamePool.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>
#include <string>
#include <unordered_map>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/stat.h>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif
#endif

namespace Quanta {

namespace {

// Changes whenever what a parse records about a body, or how a recorded body is used, changes.
constexpr uint32_t kFormat = 1;
constexpr char kMagic[4] = {'Q', 'S', 'C', '1'};

uint64_t fnv1a(const void* data, size_t size, uint64_t hash = 1469598103934665603ull) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) {
        hash ^= p[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

void put_varint(std::vector<uint8_t>& out, uint64_t v) {
    while (v >= 0x80) { out.push_back(static_cast<uint8_t>(v) | 0x80); v >>= 7; }
    out.push_back(static_cast<uint8_t>(v));
}

void put_u64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; i++) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (p == end) { ok = false; return 0; }
            uint8_t b = *p++;
            v |= static_cast<uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    uint64_t u64() {
        if (end - p < 8) { ok = false; return 0; }
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= static_cast<uint64_t>(*p++) << (8 * i);
        return v;
    }
};

enum Flag : uint32_t {
    kFreeValid = 1u << 0, kFreeUnknown = 1u << 1, kFreeSawEval = 1u << 2, kFreeSawClass = 1u << 3,
    kMethodSuperValid = 1u << 4, kMethodReferencesSuper = 1u << 5, kEvalAnywhere = 1u << 6,
    kSuperAnywhere = 1u << 7, kEvalInNested = 1u << 8, kClassExpression = 1u << 9,
    kCapturesOuter = 1u << 10, kBodyStrict = 1u << 11,
};

uint32_t flags_of(const BodyScopeInfo& i) {
    uint32_t f = 0;
    if (i.free_valid) f |= kFreeValid;
    if (i.free_unknown) f |= kFreeUnknown;
    if (i.free_saw_eval) f |= kFreeSawEval;
    if (i.free_saw_class) f |= kFreeSawClass;
    if (i.method_super_valid) f |= kMethodSuperValid;
    if (i.method_references_super) f |= kMethodReferencesSuper;
    if (i.eval_anywhere) f |= kEvalAnywhere;
    if (i.super_anywhere) f |= kSuperAnywhere;
    if (i.eval_in_nested) f |= kEvalInNested;
    if (i.class_expression) f |= kClassExpression;
    if (i.captures_outer) f |= kCapturesOuter;
    if (i.body_strict) f |= kBodyStrict;
    return f;
}

}

std::vector<uint8_t> ScriptCache::serialize(const ScriptUnit& unit, std::string_view source) {
    // The bodies in source order, and the names they mention once each.
    std::vector<std::pair<uint32_t, const BodyScopeInfo*>> bodies;
    bodies.reserve(unit.body_scopes().size());
    for (const auto& [open, info] : unit.body_scopes()) {
        if (info.body_end > open) bodies.emplace_back(open, &info);
    }
    std::sort(bodies.begin(), bodies.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    std::unordered_map<uint32_t, uint32_t> index_of;   // NamePool id -> position in the table
    std::vector<uint32_t> table;
    auto note = [&](const FrozenIds& ids) {
        for (uint32_t id : ids) {
            if (index_of.emplace(id, static_cast<uint32_t>(table.size())).second) table.push_back(id);
        }
    };
    for (const auto& [open, info] : bodies) {
        note(info->captured);
        note(info->all_names);
        note(info->free_names);
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), kMagic, kMagic + 4);
    put_varint(out, kFormat);
    put_u64(out, fnv1a(source.data(), source.size()));
    put_varint(out, source.size());
    put_varint(out, table.size());
    for (uint32_t id : table) {
        const std::string& name = NamePool::text(id);
        put_varint(out, name.size());
        out.insert(out.end(), name.begin(), name.end());
    }
    put_varint(out, bodies.size());
    uint32_t previous = 0;
    auto put_ids = [&](const FrozenIds& ids) {
        put_varint(out, ids.size());
        std::vector<uint32_t> indices;
        indices.reserve(ids.size());
        for (uint32_t id : ids) indices.push_back(index_of[id]);
        std::sort(indices.begin(), indices.end());
        uint32_t last = 0;
        for (uint32_t i : indices) { put_varint(out, i - last); last = i; }
    };
    for (const auto& [open, info] : bodies) {
        put_varint(out, open - previous);
        previous = open;
        put_varint(out, info->body_end - open);
        put_varint(out, flags_of(*info));
        put_ids(info->captured);
        put_ids(info->all_names);
        put_ids(info->free_names);
    }
    put_u64(out, fnv1a(out.data(), out.size()));
    return out;
}

bool ScriptCache::deserialize(const uint8_t* bytes, size_t size, std::string_view source, ScriptCache& out) {
    out.entries.clear();
    if (!bytes || size < 4 + 8 + 8) return false;
    // The checksum of everything before it: a damaged cache is refused rather than trusted.
    {
        Reader tail{bytes + size - 8, bytes + size};
        if (tail.u64() != fnv1a(bytes, size - 8)) return false;
    }
    if (std::memcmp(bytes, kMagic, 4) != 0) return false;
    Reader r{bytes + 4, bytes + size - 8};
    if (r.varint() != kFormat || !r.ok) return false;
    const uint64_t hash = r.u64();
    const uint64_t length = r.varint();
    if (!r.ok || length != source.size() || hash != fnv1a(source.data(), source.size())) return false;

    const uint64_t names = r.varint();
    if (!r.ok || names > size) return false;
    std::vector<uint32_t> ids;
    ids.reserve(names);
    for (uint64_t i = 0; i < names; i++) {
        const uint64_t len = r.varint();
        if (!r.ok || static_cast<uint64_t>(r.end - r.p) < len) return false;
        ids.push_back(NamePool::intern(std::string_view(reinterpret_cast<const char*>(r.p), len)));
        r.p += len;
    }
    const uint64_t count = r.varint();
    if (!r.ok || count > size) return false;
    out.entries.reserve(count);
    uint32_t previous = 0;
    auto read_ids = [&](FrozenIds& into) -> bool {
        const uint64_t n = r.varint();
        if (!r.ok || n > size) return false;
        IdSet set;
        uint64_t index = 0;
        for (uint64_t i = 0; i < n; i++) {
            index += r.varint();
            if (!r.ok || index >= ids.size()) return false;
            set.insert(ids[index]);
        }
        into = FrozenIds(set);
        return true;
    };
    for (uint64_t i = 0; i < count; i++) {
        Entry e;
        previous += static_cast<uint32_t>(r.varint());
        e.open = previous;
        const uint64_t span = r.varint();
        const uint64_t f = r.varint();
        if (!r.ok || span == 0 || e.open + span > source.size()) return false;
        e.info.body_end = static_cast<uint32_t>(e.open + span);
        e.info.free_valid = f & kFreeValid;
        e.info.free_unknown = f & kFreeUnknown;
        e.info.free_saw_eval = f & kFreeSawEval;
        e.info.free_saw_class = f & kFreeSawClass;
        e.info.method_super_valid = f & kMethodSuperValid;
        e.info.method_references_super = f & kMethodReferencesSuper;
        e.info.eval_anywhere = f & kEvalAnywhere;
        e.info.super_anywhere = f & kSuperAnywhere;
        e.info.eval_in_nested = f & kEvalInNested;
        e.info.class_expression = f & kClassExpression;
        e.info.captures_outer = f & kCapturesOuter;
        e.info.body_strict = f & kBodyStrict;
        if (!read_ids(e.info.captured) || !read_ids(e.info.all_names) || !read_ids(e.info.free_names)) return false;
        out.entries.push_back(std::move(e));
    }
    if (!r.ok || r.p != r.end) {
        out.entries.clear();
        return false;
    }
    return true;
}


namespace {

// QUANTA_PARSE_CACHE=dir puts the files there; =0, =off or set empty turns the cache off. Unset, they go in the user's
// cache directory: $XDG_CACHE_HOME/quanta or ~/.cache/quanta, %LOCALAPPDATA%\quanta\cache on Windows. Empty when
// there is nowhere to put them.
const std::string& cache_dir() {
    static const std::string dir = []() -> std::string {
        if (const char* e = std::getenv("QUANTA_PARSE_CACHE")) {
            const std::string v(e);
            if (v.empty() || v == "0" || v == "off") return {};
            return v;
        }
#if defined(_WIN32)
        if (const char* l = std::getenv("LOCALAPPDATA"); l && l[0]) return std::string(l) + "\\quanta\\cache";
        return {};
#else
        if (const char* x = std::getenv("XDG_CACHE_HOME"); x && x[0] == '/') return std::string(x) + "/quanta";
        if (const char* h = std::getenv("HOME"); h && h[0] == '/') return std::string(h) + "/.cache/quanta";
        return {};
#endif
    }();
    return dir;
}

// Every rebuild of the engine names its files apart (engine_tag), so the files of older builds stay behind: past
// kMaxFiles in the directory, the ones used longest ago go.
constexpr size_t kMaxFiles = 64;

void prune_cache_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (fs::directory_iterator it(cache_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        if (p.extension() != ".qsc") continue;
        std::error_code tec;
        const auto t = fs::last_write_time(p, tec);
        if (!tec) files.emplace_back(t, p);
    }
    // (Room for the one about to be written.)
    if (files.size() < kMaxFiles) return;
    std::sort(files.begin(), files.end());
    for (size_t i = 0; i + kMaxFiles - 1 < files.size(); i++) fs::remove(files[i].second, ec);
}

size_t cache_min_bytes() {
    static const size_t min = [] {
        const char* e = std::getenv("QUANTA_PARSE_CACHE_MIN");
        return e && e[0] ? static_cast<size_t>(std::strtoull(e, nullptr, 10)) : static_cast<size_t>(64 * 1024);
    }();
    return min;
}

// Which engine wrote a file: the binary's size and modification time where they can be read, the time this file
// was compiled otherwise. A cache records what one build of the parser concluded about a body, and another build
// may conclude something else.
uint64_t engine_tag() {
    static const uint64_t tag = [] {
        uint64_t h = fnv1a(__DATE__ " " __TIME__, sizeof(__DATE__ " " __TIME__));
        h = fnv1a(&kFormat, sizeof kFormat, h);
#if defined(__linux__)
        struct stat st;
        if (::stat("/proc/self/exe", &st) == 0) {
            const uint64_t parts[3] = {static_cast<uint64_t>(st.st_size), static_cast<uint64_t>(st.st_mtime), static_cast<uint64_t>(st.st_ino)};
            h = fnv1a(parts, sizeof parts, h);
        }
#endif
        return h;
    }();
    return tag;
}

std::string cache_path(std::string_view source) {
    char name[96];
    std::snprintf(name, sizeof name, "/%016llx-%zu-%016llx.qsc", static_cast<unsigned long long>(fnv1a(source.data(), source.size())), source.size(),
                  static_cast<unsigned long long>(engine_tag()));
    return cache_dir() + name;
}

}  // namespace

bool ScriptCache::file_cache_wanted(size_t source_size) {
    return !cache_dir().empty() && source_size >= cache_min_bytes() && source_size < 0xFFFFFFFFu;
}

bool ScriptCache::load_file(std::string_view source, ScriptCache& out) {
    if (!file_cache_wanted(source.size())) return false;
    const std::string path = cache_path(source);
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> bytes;
    if (std::fseek(f, 0, SEEK_END) == 0) {
        const long n = std::ftell(f);
        if (n > 0 && std::fseek(f, 0, SEEK_SET) == 0) {
            bytes.resize(static_cast<size_t>(n));
            if (std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear();
        }
    }
    std::fclose(f);
    if (bytes.empty() || !deserialize(bytes.data(), bytes.size(), source, out)) return false;
    // Used now: the pruning keeps the files used last.
    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
    return true;
}

void ScriptCache::save_file(const ScriptUnit& unit, std::string_view source) {
    if (!file_cache_wanted(source.size())) return;
    const std::string path = cache_path(source);
#if defined(__unix__) || defined(__APPLE__)
    if (::access(path.c_str(), F_OK) == 0) return;
#endif
    const std::vector<uint8_t> bytes = serialize(unit, source);
    // Written beside it and renamed into place, so a reader never sees half a file (the checksum would refuse it, but
    // the file would have to be written again).
    const std::string tmp = path + ".tmp" + std::to_string(static_cast<unsigned long>(
#if defined(__unix__) || defined(__APPLE__)
        ::getpid()
#else
        0
#endif
    ));
    std::error_code ec;
    std::filesystem::create_directories(cache_dir(), ec);
    prune_cache_dir();
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    if (std::fclose(f) != 0 || !ok) { std::remove(tmp.c_str()); return; }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) std::remove(tmp.c_str());
}

}
