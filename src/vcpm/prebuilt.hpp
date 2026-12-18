// src/vcpm/prebuilt.hpp — V25-R2: the prebuilt binary channel's mechanism.
//
// Pure + total: URL templating, digest resolution, fetch through the probed
// downloader, SHA-256 verification. The install lane (main.cpp) composes
// these; nothing here touches the model — it judges, the lane acts. The
// laws:
//   - THE PROBE LAW: curl on PATH decides (command -v); absent -> honest
//     death data naming the tool, never a silent degrade.
//   - THE DIGEST LAW: a string pin IS the digest; a map is keyed <os>-<arch>
//     / <triple> — lookup order: os-arch first (the drawn example's shape),
//     then triple. No entry -> honest death data naming the platform's OWN
//     words and the declared keys (never a fabricated digest).
//   - THE TAMPER LAW (composed by the lane): a mismatch REPORTS expected +
//     actual; the lane deletes the tainted archive and dies before any lock
//     is born. This module never deletes — it judges.
//   - THE TEMPLATE LAW: {{os}}/{{arch}}/{{triple}}/{{version}} substitute
//     in ONE pass (a value containing a token never re-substitutes);
//     unknown tokens ride LITERAL — dying on them is product knowledge.
//
// The powershell downloader (the drawn spec's Windows channel) awaits a
// Windows box — the msvc precedent: plumbing, ledgered, never guessed.

#pragma once

#include "vcpm/sha256.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace vcpm::prebuilt {

// The URL template's drawn vocabulary, substituted in ONE pass.
inline std::string substitute_url(const std::string& tpl,
                                  const std::string& os,
                                  const std::string& arch,
                                  const std::string& triple,
                                  const std::string& version) {
    std::string out;
    out.reserve(tpl.size());
    size_t i = 0;
    while (i < tpl.size()) {
        if (tpl.compare(i, 2, "{{") == 0) {
            const size_t close = tpl.find("}}", i + 2);
            if (close != std::string::npos) {
                const std::string token = tpl.substr(i + 2, close - i - 2);
                if (token == "os") {
                    out += os;
                } else if (token == "arch") {
                    out += arch;
                } else if (token == "triple") {
                    out += triple;
                } else if (token == "version") {
                    out += version;
                } else {
                    out.append(tpl, i, close + 2 - i); // literal, honestly
                }
                i = close + 2;
                continue;
            }
        }
        out += tpl[i++];
    }
    return out;
}

// The cache file name: <name>-<version>-<url basename, query cut>. The
// empty-basename fallback keeps the name honest (a url ending in "/" still
// names a cache entry).
inline std::string cache_file_name(const std::string& name,
                                   const std::string& version,
                                   const std::string& url) {
    std::string base = url;
    const size_t q = base.find('?');
    if (q != std::string::npos) base = base.substr(0, q);
    const size_t slash = base.rfind('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    if (base.empty()) base = "archive";
    return name + "-" + version + "-" + base;
}

// THE ROOT LAW's single source of truth: the extraction root lives at
// <deps_dir>/prebuilt/<name>-<version>-<triple>/. The install lane
// (extract) and the build lane (flags) MUST agree on the path — or the
// build reads a root nobody wrote.
inline std::string prebuilt_root_dir(const std::string& deps_dir,
                                     const std::string& name,
                                     const std::string& version,
                                     const std::string& triple) {
    return (std::filesystem::path(deps_dir) / "prebuilt" /
            (name + "-" + version + "-" + triple))
        .string();
}

struct digest_result {
    bool ok = false;
    std::string digest;
    std::string error;
};

// THE DIGEST LAW — see the header comment. The error names the platform's
// OWN words and the declared keys (the lying-oracle guard: a generic
// "no digest" would pass for every death).
inline digest_result
resolve_digest(const std::string& sha256,
               const std::map<std::string, std::string>& platform_map,
               const std::string& os, const std::string& arch,
               const std::string& triple) {
    digest_result r;
    if (!sha256.empty()) {
        r.ok = true;
        r.digest = sha256;
        return r;
    }
    const std::string os_arch = os + "-" + arch;
    auto it = platform_map.find(os_arch);
    if (it == platform_map.end() && !triple.empty())
        it = platform_map.find(triple);
    if (it != platform_map.end()) {
        r.ok = true;
        r.digest = it->second;
        return r;
    }
    std::string keys;
    for (const auto& kv : platform_map) {
        if (!keys.empty()) keys += ", ";
        keys += kv.first;
    }
    r.error = "sha256 map has no entry for this platform — keys declared: " +
              (keys.empty() ? std::string("(none)") : keys) +
              " (platform: os-arch \"" + os_arch + "\", triple \"" + triple +
              "\")";
    return r;
}

struct fetch_result {
    bool ok = false;
    std::string error;
};

// Shell-quoting: single quotes, embedded ' escaped — a path with spaces is
// a path, not a shell injection.
inline std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

// THE PROBE LAW: curl on PATH decides. The fetch is `curl -fsSL <url> -o
// <dest>` — -f fails on HTTP errors, -S surfaces the error text, -L follows
// the redirects release CDNs ride. The dest's parent is created HERE (curl
// -o never creates directories). Shell-quoting: single quotes, embedded '
// escaped — a url with spaces is a url, not a shell injection.
inline fetch_result fetch(const std::string& url, const std::string& dest) {
    fetch_result r;
    if (std::system("command -v curl >/dev/null 2>&1") != 0) {
        r.error = "curl not found on PATH (the downloader probe)";
        return r;
    }
    const auto shq = shell_quote;
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(dest).parent_path(), ec);
    if (ec) {
        r.error = "cannot create cache dir: " + ec.message();
        return r;
    }
    const std::string cmd = "curl -fsSL " + shq(url) + " -o " + shq(dest) +
                            " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) {
        r.error = "<popen failed>";
        return r;
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int status = pclose(p);
    if (status != 0) {
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
            out.pop_back();
        r.error = "download failed" + (out.empty() ? std::string() : ": " + out) +
                  " (url: " + url + ")";
        return r;
    }
    r.ok = true;
    return r;
}

struct verify_result {
    bool ok = false;
    std::string actual;
    std::string error;
};

// THE TAMPER LAW's judge: the file's SHA-256 against the pin —
// case-insensitive hex (a digest is a digest, however capitalized). The
// error carries expected AND actual (the drawn spec's own words); the lane
// owns the deletion.
inline verify_result verify_file(const std::string& path,
                                 const std::string& expected) {
    verify_result r;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        r.error = "cannot read " + path;
        return r;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    r.actual = sha256::hex(ss.str());
    const auto lower = [](std::string s) {
        for (auto& c : s)
            c = static_cast<char>(
                std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    if (lower(r.actual) != lower(expected)) {
        r.error = "SHA-256 mismatch — expected " + expected + ", actual " +
                  r.actual;
        return r;
    }
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// V25-R3: THE EXTRACTION — zip-slip-safe unpacking into the prebuilt root.
// ---------------------------------------------------------------------------

// The drawn format set — the four channels upstream release archives ride.
enum class format { none, tar_gz, tar_xz, tar_zst, zip };

inline format detect_format(const std::string& path) {
    std::string base = path;
    const size_t slash = base.rfind('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    const auto ends = [&base](const char* s) {
        const size_t n = std::strlen(s);
        return base.size() >= n &&
               base.compare(base.size() - n, n, s) == 0;
    };
    if (ends(".tar.gz")) return format::tar_gz;
    if (ends(".tar.xz")) return format::tar_xz;
    if (ends(".tar.zst")) return format::tar_zst;
    if (ends(".zip")) return format::zip;
    return format::none;
}

// THE ZIP-SLIP LAW's judge: an entry is SAFE when it is neither absolute
// (leading "/") nor carries a ".." path component. The tool's OWN strip
// behavior is version-dependent folklore (probed: unzip 6.x silently
// FLATTENS "../evil" into the root, rc=0 — a renamed lie); vcpm's
// validation is the law: tainted entries die, nothing is renamed, nothing
// escapes.
inline bool entry_is_safe(const std::string& entry) {
    if (entry.empty() || entry[0] == '/') return false;
    size_t start = 0;
    while (true) {
        const size_t slash = entry.find('/', start);
        const std::string comp =
            entry.substr(start, slash == std::string::npos
                                    ? std::string::npos
                                    : slash - start);
        if (comp == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

struct list_result {
    bool ok = false;
    std::vector<std::string> entries;
    std::string error;
};

// THE LISTING: stdout ONLY — tar's "Removing leading `../` from member
// names" warning rides STDERR, and folding it into the entry list would
// fabricate entries (the V11 capture_stdout law, one channel over).
inline list_result list_entries(const std::string& archive, format fmt) {
    list_result r;
    std::string cmd;
    switch (fmt) {
    case format::tar_gz:
        cmd = "tar -tzf " + shell_quote(archive);
        break;
    case format::tar_xz:
        cmd = "tar -tJf " + shell_quote(archive);
        break;
    case format::tar_zst:
        cmd = "tar --zstd -tf " + shell_quote(archive);
        break;
    case format::zip:
        cmd = "unzip -Z -1 " + shell_quote(archive);
        break;
    case format::none:
        r.error = "internal: list_entries on an undetected format";
        return r;
    }
    FILE* p = popen(cmd.c_str(), "r"); // no 2>&1: stdout only
    if (!p) {
        r.error = "<popen failed>";
        return r;
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int status = pclose(p);
    if (status != 0) {
        r.error = "cannot list archive entries (the listing probe failed)";
        return r;
    }
    size_t pos = 0;
    while (pos <= out.size()) {
        const size_t nl = out.find('\n', pos);
        std::string line = out.substr(
            pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) r.entries.push_back(line);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    r.ok = true;
    return r;
}

struct extract_result {
    bool ok = false;
    std::string error;
};

// THE EXTRACTION LAW: detect -> probe -> LIST -> validate EVERY entry ->
// fresh root -> extract. The validation precedes the FIRST byte written (a
// tainted archive is never touched on disk); the fresh-root law (rm -rf,
// then extract) keeps the tree deterministic — an update-in-place tree is
// an idempotence lie (the V18-R3 precedent). The unknown format dies
// naming the basename AND the closed set (the lying-oracle guard).
inline extract_result extract(const std::string& archive,
                              const std::string& root) {
    extract_result r;
    const format fmt = detect_format(archive);
    if (fmt == format::none) {
        std::string base = archive;
        const size_t slash = base.rfind('/');
        if (slash != std::string::npos) base = base.substr(slash + 1);
        r.error = "unsupported archive format (\"" + base +
                  "\"; supported: .tar.gz, .tar.xz, .tar.zst, .zip)";
        return r;
    }
    // THE PROBE LAW: the format's tool must exist on PATH.
    const char* tool = (fmt == format::zip) ? "unzip" : "tar";
    if (std::system((std::string("command -v ") + tool +
                     " >/dev/null 2>&1")
                        .c_str()) != 0) {
        r.error =
            std::string(tool) + " not found on PATH (the extractor probe)";
        return r;
    }
    // THE ZIP-SLIP LAW: every entry validated BEFORE a byte is written.
    const auto lr = list_entries(archive, fmt);
    if (!lr.ok) {
        r.error = lr.error;
        return r;
    }
    for (const auto& e : lr.entries) {
        if (!entry_is_safe(e)) {
            r.error = "archive entry \"" + e +
                      "\" is a zip-slip attempt (path traversal or absolute) "
                      "— refusing to extract";
            return r;
        }
    }
    // THE FRESH-ROOT LAW.
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    if (ec) {
        r.error = "cannot create extraction root: " + ec.message();
        return r;
    }
    std::string cmd;
    switch (fmt) {
    case format::tar_gz:
        cmd = "tar -xzf " + shell_quote(archive) + " -C " + shell_quote(root);
        break;
    case format::tar_xz:
        cmd = "tar -xJf " + shell_quote(archive) + " -C " + shell_quote(root);
        break;
    case format::tar_zst:
        cmd = "tar --zstd -xf " + shell_quote(archive) + " -C " +
              shell_quote(root);
        break;
    case format::zip:
        cmd = "unzip -q " + shell_quote(archive) + " -d " +
              shell_quote(root);
        break;
    case format::none:
        r.error = "internal: extract on an undetected format";
        return r;
    }
    FILE* p = popen((cmd + " 2>&1").c_str(), "r");
    if (!p) {
        r.error = "<popen failed>";
        return r;
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int status = pclose(p);
    if (status != 0) {
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
            out.pop_back();
        r.error = "extraction failed" +
                  (out.empty() ? std::string() : ": " + out);
        return r;
    }
    r.ok = true;
    return r;
}

} // namespace vcpm::prebuilt