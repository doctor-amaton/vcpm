// src/vcpm/caps_cache.hpp — V6/R5: the probe cache, a PERFORMANCE layer and
// never a correctness one.
//
// MILESTONES V6: "cache passing probes in ~/.vcpm/host-caps.json (keyed by
// OS/distro version) for 0ms steady-state startup". The npm appeal is SPEED;
// a preflight that re-runs a dozen shell probes on every invocation would feel
// slower than the thing it mocks.
//
// THE LAWS:
//   - Only PASSING probes are stored. A missing verdict is re-probed EVERY
//     time — the cache never launders a failure into a pass.
//   - The whole cache is keyed by the OS/distro version (ID + VERSION_ID from
//     /etc/os-release). A key change discards everything: a distro change
//     re-probes from scratch, honestly.
//   - Every read failure (missing, corrupt, wrong shape) is silence: an empty
//     cache. Every write failure is silence too: no build ever breaks over
//     cache I/O. The cache is best-effort by contract.
//   - Seeding SUPPRESSES probes; it never fabricates report entries. A cached
//     name only appears in a report when some current fact (graph trigger or
//     declared systemDependency) involves it.
//
// Pure + header-only, same discipline as its siblings: the only impure acts
// are getenv (the CLI hands the process environment over) and the file I/O,
// both total here.

#pragma once

#include "vcpm/json.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace vcpm::caps {

// The cache contents: the OS key it was written under + the names that passed.
struct caps_cache {
    std::string os;                    // "" = no cache / discarded
    std::vector<std::string> satisfied; // capability & entry names, as reported
};

// Minimal JSON string escaping (backslash + quote) — the os key and capability
// names are our own words, but totality is totality.
inline std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out;
}

// Strip one layer of quoting from an os-release value (ID="x" → x).
inline std::string os_release_unquote(const std::string& v) {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
        return v.substr(1, v.size() - 2);
    return v;
}

// PURE: parse os-release text into the OS key — "ID VERSION_ID", the distro's
// own words. No ID (or no text) → "unknown", the honest fallback.
inline std::string os_key_from(std::string_view text) {
    std::string id, vid;
    std::string_view rest(text);
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const auto line = rest.substr(0, nl);
        rest = (nl == std::string_view::npos) ? std::string_view{}
                                              : rest.substr(nl + 1);
        if (line.substr(0, 3) == "ID=")
            id = os_release_unquote(std::string(line.substr(3)));
        else if (line.substr(0, 11) == "VERSION_ID=")
            vid = os_release_unquote(std::string(line.substr(11)));
    }
    if (id.empty()) return "unknown";
    return vid.empty() ? id : id + " " + vid;
}

// The current OS key: read the real /etc/os-release. Total: missing file,
// unreadable file, or empty file → os_key_from("") → "unknown".
inline std::string os_key() {
    std::ifstream in("/etc/os-release");
    std::string text, line;
    while (std::getline(in, line)) {
        text += line;
        text += '\n';
    }
    return os_key_from(text);
}

// The cache file location: VCPM_CACHE_HOME (the test seam) → $HOME/.vcpm →
// "" (cache disabled: nowhere honest to write). Never throws.
inline std::string cache_path() {
    if (const char* d = std::getenv("VCPM_CACHE_HOME"); d && *d)
        return std::string(d) + "/host-caps.json";
    if (const char* h = std::getenv("HOME"); h && *h)
        return std::string(h) + "/.vcpm/host-caps.json";
    return "";
}

// Total reader: missing, unreadable, corrupt, or wrong shape → empty cache.
// Half a cache is no cache: any shape deviation discards the whole file.
inline caps_cache cache_load(const std::string& path) {
    caps_cache empty;
    if (path.empty()) return empty;
    std::ifstream in(path, std::ios::binary);
    if (!in) return empty;
    std::string text, line;
    while (std::getline(in, line)) {
        text += line;
        text += '\n';
    }
    const auto parsed = vcpm::json::parse(text, path);
    if (!parsed.ok) return empty;
    const auto& v = parsed.value;
    if (!v.is_object()) return empty;
    if (!v.contains("os") || !v["os"].is_string()) return empty;
    if (!v.contains("satisfied") || !v["satisfied"].is_array()) return empty;
    caps_cache c;
    c.os = v["os"].get<std::string>();
    for (const auto& el : v["satisfied"]) {
        if (!el.is_string()) return empty;
        c.satisfied.push_back(el.get<std::string>());
    }
    return c;
}

// Best-effort writer: create the parent dir, write the JSON. Any failure →
// false; the caller never treats the cache as required. Names are written in
// the order given (the CLI sorts before saving — deterministic bytes).
inline bool cache_save(const std::string& path, const caps_cache& c) {
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "{\"os\": \"" << json_escape(c.os) << "\", \"satisfied\": [";
    for (size_t i = 0; i < c.satisfied.size(); ++i) {
        if (i) out << ", ";
        out << "\"" << json_escape(c.satisfied[i]) << "\"";
    }
    out << "]}\n";
    out.flush();
    return out.good();
}

} // namespace vcpm::caps