// src/vcpm/install.cpp — the install/uninstall organ: the generated vcpkg
// manifest, the preflight trio, prefix staging, and the two command handlers.
#include "vcpm/install.hpp"

#include <nlohmann/json.hpp>

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "vcpm/build.hpp"
#include "vcpm/caps_cache.hpp"
#include "vcpm/cli_state.hpp"
#include "vcpm/cli_util.hpp"
#include "vcpm/glob.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/resolution.hpp"
#include "vcpm/sha256.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {
namespace {
// --- the version database: vcpm resolves ranges itself ----------------------
//
// npm-style ranges have no wire equivalent in vcpkg: the `name@spec` form is
// rejected outright, so every version constraint demands a builtin-baseline.
// The resolver reads the registry's OWN version database
// ($VCPKG_ROOT/versions/<first-char>/<name>.json, newest-first) and pins the
// best EXACT match. Matching is on VERSION only — the highest satisfying
// version wins; port-version breaks ties. The pin renders as "version", or
// "version#port-version" when the port-version is non-zero.
//
// THREE-STATE PROBE LAW: VCPKG_ROOT unset -> degrade; git fails or no
// versions/ -> degrade; versions/ present -> resolve-or-die. Degradation is
// honest (a note naming the unprobeable registry), never silent; a probeable
// DB that cannot satisfy a spec is DEATH, naming the spec.

struct db_version_entry {
    std::string version;
    long port_version = 0;
};

// Total version part splitting: "1.2.3" -> {1,2,3}. A non-numeric segment
// contributes its leading digits (none -> 0): totality over cleverness —
// the comparator never throws, never rejects; garbage matches nothing.
std::vector<long> split_version_parts(const std::string& v) {
    std::vector<long> parts;
    size_t pos = 0;
    while (true) {
        const size_t dot = v.find('.', pos);
        const std::string seg = dot == std::string::npos
                                    ? v.substr(pos)
                                    : v.substr(pos, dot - pos);
        long n = 0;
        for (const char c : seg) {
            if (c < '0' || c > '9') break;
            n = n * 10 + (c - '0');
        }
        parts.push_back(n);
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    if (parts.empty()) parts.push_back(0);
    return parts;
}

// Total comparator: missing parts pad 0, compare lexicographically.
int compare_versions(const std::string& a, const std::string& b) {
    const auto pa = split_version_parts(a);
    const auto pb = split_version_parts(b);
    const size_t n = std::max(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        const long x = i < pa.size() ? pa[i] : 0;
        const long y = i < pb.size() ? pb[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

// One npm comparator: an operator + a version. A space-joined spec ANDs
// its comparators (the conjunction law); "*" always satisfies.
struct spec_comparator {
    std::string op;      // "=", "^", "~", ">=", "<=", ">", "<", "*"
    std::string version; // the demanded version ("" for "*")
};

std::vector<spec_comparator> parse_spec(const std::string& spec) {
    std::vector<spec_comparator> out;
    size_t pos = 0;
    while (pos < spec.size()) {
        while (pos < spec.size() &&
               std::isspace(static_cast<unsigned char>(spec[pos])))
            ++pos;
        if (pos >= spec.size()) break;
        const size_t start = pos;
        while (pos < spec.size() &&
               !std::isspace(static_cast<unsigned char>(spec[pos])))
            ++pos;
        const std::string token = spec.substr(start, pos - start);
        spec_comparator c;
        if (token.size() >= 2 && (token.compare(0, 2, ">=") == 0 ||
                                  token.compare(0, 2, "<=") == 0)) {
            c.op = token.substr(0, 2);
            c.version = token.substr(2);
        } else if (!token.empty() && (token[0] == '=' || token[0] == '^' ||
                                      token[0] == '~' || token[0] == '>' ||
                                      token[0] == '<')) {
            c.op = std::string(1, token[0]);
            c.version = token.substr(1);
        } else if (token == "*") {
            c.op = "*";
        } else {
            c.op = "="; // a bare version is an exact demand
            c.version = token;
        }
        out.push_back(std::move(c));
    }
    return out;
}

// npm's caret/tilde ceiling, rendered over the padded demand: a caret
// bumps the LEFTMOST NON-ZERO component (an all-zero demand, ^0, bumps
// the major); a tilde bumps the minor when one is given, else the major.
// The range is [demand, ceiling).
std::vector<long> npm_ceiling(const std::string& op,
                               const std::string& version) {
    const auto dp = split_version_parts(version);
    std::vector<long> ceil = dp;
    while (ceil.size() < 3) ceil.push_back(0);
    if (op == "^") {
        size_t i = 0;
        while (i < ceil.size() && ceil[i] == 0) ++i;
        if (i == ceil.size()) i = 0; // ^0: bump the major
        ceil[i] += 1;
        for (size_t j = i + 1; j < ceil.size(); ++j) ceil[j] = 0;
    } else { // "~"
        const size_t bump = dp.size() >= 2 ? 1 : 0; // minor given? else major
        ceil[bump] += 1;
        for (size_t j = bump + 1; j < ceil.size(); ++j) ceil[j] = 0;
    }
    return ceil;
}

bool comparator_matches(const spec_comparator& c, const std::string& cand) {
    if (c.op == "*") return true;
    const int cmp = compare_versions(cand, c.version);
    if (c.op == "=") return cmp == 0;
    if (c.op == ">") return cmp > 0;
    if (c.op == ">=") return cmp >= 0;
    if (c.op == "<") return cmp < 0;
    if (c.op == "<=") return cmp <= 0;
    // "^" / "~": the demand is the range's floor; the ceiling is exclusive.
    if (cmp < 0) return false;
    const auto cand_parts = split_version_parts(cand);
    const auto ceil = npm_ceiling(c.op, c.version);
    for (size_t i = 0; i < ceil.size(); ++i) {
        const long x = i < cand_parts.size() ? cand_parts[i] : 0;
        if (x != ceil[i]) return x < ceil[i];
    }
    return false; // equal to the ceiling -> excluded
}

// Reads one port's version database: $VCPKG_ROOT/versions/<first-char>-/<name>.json.
// TOTAL: unset VCPKG_ROOT, absent file, unparseable JSON, wrong shape ->
// empty; the resolver then finds no match (resolve-or-die under the
// three-state law — a corrupt DB is the registry's truth, not an exception).
std::vector<db_version_entry> read_version_db(const std::string& name) {
    std::vector<db_version_entry> out;
    const char* root = std::getenv("VCPKG_ROOT");
    if (root == nullptr || *root == '\0' || name.empty()) return out;
    const std::string letter(
        1, static_cast<char>(std::tolower(static_cast<unsigned char>(name[0]))));
    const fs::path db = fs::path(root) / "versions" / (letter + "-") /
                        (name + ".json");
    std::ifstream in(db, std::ios::binary);
    if (!in) return out;
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return out;
    if (!j.contains("versions") || !j["versions"].is_array()) return out;
    for (const auto& e : j["versions"]) {
        if (!e.is_object()) continue;
        db_version_entry v;
        if (e.contains("version") && e["version"].is_string())
            v.version = e["version"].get<std::string>();
        if (e.contains("port-version") &&
            e["port-version"].is_number_integer())
            v.port_version = e["port-version"].get<long>();
        if (!v.version.empty()) out.push_back(std::move(v));
    }
    return out;
}

// The three-state probe, part two: the DB is probeable when VCPKG_ROOT
// names a registry that HAS a versions/ layout AND the baseline probe
// succeeded (overrides demand a builtin-baseline; no baseline -> nothing
// to pin against -> the honest degrade).
bool version_db_probeable(const std::string& baseline) {
    if (baseline.empty()) return false;
    const char* root = std::getenv("VCPKG_ROOT");
    if (root == nullptr || *root == '\0') return false;
    std::error_code ec;
    return fs::is_directory(fs::path(root) / "versions", ec) && !ec;
}

// Resolve an npm-style spec against the version DB: the highest satisfying
// version wins (port-version breaks ties). Returns the pin in vcpkg's own
// version syntax ("version" / "version#port-version"), or "" when nothing
// satisfies. TOTAL: a malformed spec matches nothing — it dies upstream
// naming the spec, never as an exception.
std::string resolve_spec_against_db(const std::string& spec,
                                     const std::vector<db_version_entry>& db) {
    const auto comparators = parse_spec(spec);
    if (comparators.empty()) return "";
    const db_version_entry* best = nullptr;
    for (const auto& e : db) {
        bool ok = true;
        for (const auto& c : comparators) {
            if (!comparator_matches(c, e.version)) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        if (best == nullptr ||
            compare_versions(e.version, best->version) > 0 ||
            (compare_versions(e.version, best->version) == 0 &&
             e.port_version > best->port_version))
            best = &e;
    }
    if (best == nullptr) return "";
    if (best->port_version > 0)
        return best->version + "#" + std::to_string(best->port_version);
    return best->version;
}

// Version-spec normalization (semantics in, flags out): empty/`*` → bare
// name; operator-prefixed → through verbatim; bare version → `=version`.
std::string normalize_spec(const std::string& spec) {
    if (spec.empty() || spec == "*") return "";
    const char c = spec[0];
    if (c == '=' || c == '<' || c == '>' || c == '^' || c == '~') return spec;
    return "=" + spec;
}

// vcpkg's package-name law, mirrored from the tool's own rejection
// (vcpkg rejects "gtest_main" with "must be lowercase
// alphanumeric+hyphens"). A name that can NEVER be a vcpkg package (underscore,
// uppercase, punctuation) rides the pkg-config channel only: filtered from the
// generated vcpkg.json, with an honest note. The character-class rule is
// deliberately permissive about hyphen placement — if vcpkg ever rejects a name
// this accepts, vcpkg's own error is the honest one, at install time, as today.
bool is_vcpkg_package_name(const std::string& s) {
    if (s.empty()) return false;
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '-';
        if (!ok) return false;
    }
    return true;
}

// The system channel's VERSION probe (V2.2-R1): the host's own pkg-config,
// the SAME binary the system-first filter probes (PKG_CONFIG env wins, PATH
// fallback). An unprobeable version degrades to "" (the honest absence —
// the channel fact stands on its own without the version).
std::string host_pkg_config_version(const std::string& name) {
    const char* pc_env = std::getenv("PKG_CONFIG");
    const std::string pc =
        (pc_env && *pc_env != '\0') ? pc_env : "pkg-config";
    if (!have_command(pc)) return "";
    std::string captured;
    if (capture_cmd(pc + " --modversion '" + name + "'", captured) != 0)
        return "";
    return trim(captured);
}

// --- Install — the vcpkg channel ---------------------------------------
//
// Writes the generated .dependencies/vcpkg.json, runs `vcpkg install` with cwd
// .dependencies/ and a project-local binary cache, propagates vcpkg's exit
// code, then normalizes vcpkg's vcpkg_installed/<triplet>/ into
// .dependencies/installed/<triplet>. Only .dependencies/ is ever touched —
// the sacred clean law, observed at the source.

// The install preflight: run the dry-run oracle from .dependencies/, probe the
// host, and fail fast BEFORE vcpkg builds anything when a capability is missing.
// Returns 0 to proceed — all satisfied, preflight disabled, or the dry-run itself
// failed (a failing dry-run is vcpkg's problem; its error surfaces in the real
// install, never masked by a fabricated preflight failure). 1 to abort.
int install_preflight(const fs::path& deps_dir, bool enabled,
                      const std::vector<vcpm::hostdeps::sysdep>& declared = {}) {
    if (!enabled) return 0;
    const std::string cmd =
        "cd '" + deps_dir.string() + "' && vcpkg install --dry-run";
    const captured_run cap = capture(cmd);
    if (cap.code != 0) return 0; // defer: let the real install tell the truth
    const auto pm = vcpm::hostdeps::detect_package_manager();
    const auto report = run_preflight_cached(cap.out, pm, declared);
    return print_preflight(report, false) ? 1 : 0;
}

// --- Prefix staging — the product's journey from .build/bin to the prefix
//
// ONE LAW, EVERY ENTRY extends here: the staging source is ALWAYS the build
// graph's product (.build/bin), never a recompile. Copy, don't rebuild: what
// you test is what you ship, byte for byte — the receipt proves it with
// SHA-256. The sacred law holds: staging writes ONLY under <prefix>, never
// the source tree, never .git.

// Strips a glob pattern's static prefix from a match: pattern "data/**/*.md"
// has static prefix ["data"], so match "data/ui/panel.md" stages as
// "ui/panel.md" below the declared <to> directory. A fully-literal pattern
// stages its basename (the pattern IS the filename, not a tree).
std::string asset_rel(const std::string& pattern, const std::string& match) {
    const auto psegs = vcpm::glob::split_pattern(pattern);
    std::size_t k = 0;
    while (k < psegs.size() && !vcpm::glob::has_magic(psegs[k])) ++k;
    std::vector<std::string> msegs;
    std::size_t start = 0;
    while (true) {
        const std::size_t slash = match.find('/', start);
        if (slash == std::string::npos) {
            msegs.push_back(match.substr(start));
            break;
        }
        msegs.push_back(match.substr(start, slash - start));
        start = slash + 1;
    }
    if (k >= msegs.size()) return msegs.back(); // literal pattern: basename
    std::string rel;
    for (std::size_t i = k; i < msegs.size(); ++i) {
        if (!rel.empty()) rel += '/';
        rel += msegs[i];
    }
    return rel;
}

// The .pc content for an installed lib target. Deterministic bytes
// (no timestamp — the byte-stability law the receipt inherits). ${prefix}
// stays UNEXPANDED in the file: pkg-config expands it at query time, so the
// .pc relocates with the prefix tree. The shape is the ecosystem contract:
// Cflags points at the lib's staged public-header namespace
// (<prefix>/include/<name>/ — the consumable layout), Libs at the staged
// archive. No Requires:/Libs.private — a dep-free lib fabricates no
// dependency claims; the mapping channel demands a resolvable external dep
// first (a future failing test's job). The Version: line is LAW, not
// decoration: pkgconf 3.x skips a .pc that declares no Version field
// (probed: /usr/bin/pkg-config is pkgconf 3.0.11 — "file does not declare
// a `Version' field / skipping invalid file"). The caller owns the fallback.
static std::string pkgconfig_pc_content(const std::string& prefix_abs,
                                        const std::string& name,
                                        const std::string& version) {
    std::string s;
    s += "prefix=" + prefix_abs + "\n";
    s += "\n";
    s += "Name: " + name + "\n";
    s += "Description: " + name + "\n";
    s += "Version: " + version + "\n";
    s += "\n";
    s += "Cflags: -I${prefix}/include/" + name + "\n";
    s += "Libs: -L${prefix}/lib -l" + name + "\n";
    return s;
}

static int stage_project(const vcpm::manifest::model& m,
                         const std::string& manifest, const std::string& prefix,
                         const std::string& destdir, bool dry_run) {
    if (dry_run && prefix.empty()) {
        std::fputs("vcpm: error: flag '--dry-run' needs '--prefix <dir>'\n",
                   stderr);
        return 1;
    }
    if (!m.has_install) {
        std::fputs("vcpm: error: manifest declares no \"install\" block; "
                   "nothing to stage\n",
                   stderr);
        return 1;
    }
    const fs::path root = fs::path(manifest).parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path pfx(prefix);
    // THE DESTDIR LAW — the binary package's fakeroot: staged files
    // land at <destdir><prefix> (the prefix's root separator folded, the way
    // automake/Portage fold it), while the .pc prefix= and the receipt's
    // home record the TARGET prefix: a fakeroot-leaking .pc ships a package
    // that only resolves inside the build sandbox.
    fs::path staging_root = pfx;
    if (!destdir.empty()) {
        std::string d = destdir;
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        std::string p = prefix;
        size_t b = 0;
        while (b < p.size() && p[b] == '/') ++b;
        staging_root = fs::path(d + "/" + p.substr(b));
    }

    if (dry_run) {
        // Announce the plan; write NOTHING — not even .build. Zero side
        // effects, verifiable: the dry run leaves no trace but speech.
        std::printf("vcpm: dry run — would stage to %s:\n",
                    staging_root.string().c_str());
        for (const auto& name : m.install_targets) {
            const auto tgt = std::find_if(
                m.targets.begin(), m.targets.end(),
                [&](const vcpm::manifest::target& t) { return t.name == name; });
            if (tgt == m.targets.end()) continue; // parse-time schema guarantees existence
            const std::string ext =
                tgt->type == "app"
                    ? ""
                    : (tgt->linkage == "shared"
                           ? (tgt->shared_version.empty()
                                  ? ".so"
                                  : ".so." + tgt->shared_version)
                           : ".a");
            const std::string rel =
                tgt->type == "app"
                    ? "bin/" + name
                    : "lib/lib" + name + ext;
            std::printf("  %s  (%s target)\n", rel.c_str(),
                        tgt->type.c_str());
            // The symlink chain rides the dry-run too: the plan is the
            // truth, links included.
            if (tgt->type == "lib" && tgt->linkage == "shared" &&
                !tgt->shared_version.empty()) {
                std::printf("  lib/%s  (symlink)\n",
                            vcpm::manifest::detail::shared_soname(*tgt)
                                .c_str());
                std::printf("  lib/lib%s.so  (symlink)\n", name.c_str());
            }
            if (tgt->type == "lib") {
                for (const auto& inc : tgt->public_include_dirs)
                    std::printf("  include/%s/  <- %s  (public headers)\n",
                                name.c_str(), inc.c_str());
                std::printf("  lib/pkgconfig/%s.pc  (pkg-config export)\n",
                            name.c_str());
            }
        }
        for (const auto& asset : m.install_assets) {
            const auto matches =
                vcpm::glob::glob_expand(fs::path(root_s), asset.from);
            // The zero-match law (the src-glob precedent): a glob matching
            // nothing is an error, never a silent empty — a dead asset is
            // a typo or a moved directory, and staging nothing under it is
            // the silent-failure class.
            if (matches.empty()) {
                std::fprintf(stderr,
                             "vcpm: error: install asset \"%s\": glob "
                             "matches nothing\n",
                             asset.from.c_str());
                return 1;
            }
            for (const auto& match : matches) {
                std::printf("  %s/%s  (asset %s)\n", asset.to.c_str(),
                            asset_rel(asset.from, match).c_str(),
                            asset.from.c_str());
            }
        }
        return 0;
    }

    // The graph is the product: build first, stage second. Staging never
    // recompiles — it copies what the build produced (identity is pinned by
    // test: .build/bin bytes == prefix bytes, byte for byte).
    auto g = generate_project(manifest);
    if (!g.ok) return 1;
    const int rc = run_ninja(g.root_s);
    if (rc != 0) return rc;

    // Collect (prefix-relative posix path -> source file) for everything the
    // manifest promises to ship. The plan is a std::map: sorted keys, and the
    // receipt below inherits that determinism for free.
    std::map<std::string, fs::path> planned;
    std::map<std::string, bool> is_app; // receipt/permissions need the type
    for (const auto& name : m.install_targets) {
        const auto tgt = std::find_if(
            m.targets.begin(), m.targets.end(),
            [&](const vcpm::manifest::target& t) { return t.name == name; });
        if (tgt == m.targets.end()) {
            std::fprintf(stderr, "vcpm: error: install lists undeclared "
                                 "target \"%s\"\n",
                         name.c_str());
            return 1;
        }
        const std::string ext =
            tgt->type == "app"
                ? ""
                : (tgt->linkage == "shared"
                       ? (tgt->shared_version.empty()
                              ? ".so"
                              : ".so." + tgt->shared_version)
                       : ".a");
        const std::string rel =
            tgt->type == "app" ? "bin/" + name : "lib/lib" + name + ext;
        const fs::path src = fs::path(root_s) / g_build_prefix / "bin" /
                             (tgt->type == "app" ? name
                                                  : "lib" + name + ext);
        std::error_code ec;
        if (!fs::exists(src, ec)) {
            std::fprintf(stderr,
                         "vcpm: error: product %s missing after build\n",
                         src.string().c_str());
            return 1;
        }
        planned[rel] = src;
        is_app[rel] = tgt->type == "app";
        // THE SYMLINK CHAIN — staged as links, byte-for-byte: the same
        // relative target strings carry over, so the chain resolves
        // inside lib/ exactly as it does inside bin/.
        if (tgt->type == "lib" && tgt->linkage == "shared" &&
            !tgt->shared_version.empty()) {
            const std::string soname =
                vcpm::manifest::detail::shared_soname(*tgt);
            const fs::path bin = fs::path(root_s) / g_build_prefix / "bin";
            planned["lib/" + soname] = bin / soname;
            is_app["lib/" + soname] = false;
            planned["lib/lib" + name + ".so"] = bin / ("lib" + name + ".so");
            is_app["lib/lib" + name + ".so"] = false;
        }
    }
    // Lib public headers: each installed lib carries its own consumable
    // include namespace under <prefix>/include/<name>/ (CMake PUBLIC
    // semantics, staged).
    for (const auto& name : m.install_targets) {
        const auto tgt = std::find_if(
            m.targets.begin(), m.targets.end(),
            [&](const vcpm::manifest::target& t) { return t.name == name; });
        if (tgt == m.targets.end() || tgt->type != "lib") continue;
        for (const auto& inc : tgt->public_include_dirs) {
            const fs::path src_dir = fs::path(root_s) / inc;
            std::error_code ec;
            if (!fs::is_directory(src_dir, ec)) continue; // schema-checked; paranoia
            for (fs::recursive_directory_iterator it(src_dir, ec), end; it != end;
                 it.increment(ec)) {
                if (!it->is_regular_file()) continue;
                std::error_code rec;
                const std::string rel =
                    fs::relative(it->path(), src_dir, rec).generic_string();
                if (rec) continue; // unreachable in practice; honesty anyway
                planned["include/" + name + "/" + rel] = it->path();
                is_app["include/" + name + "/" + rel] = false;
            }
        }
    }
    // Assets: glob-expanded from the source tree, relative subdirectories
    // below the glob's static prefix preserved. Glob against root_s (the
    // house pattern: an empty parent_path is NOT a valid glob root).
    // The zero-match law applies (the src-glob precedent): a dead asset
    // glob dies naming the pattern before anything is staged.
    for (const auto& asset : m.install_assets) {
        const auto matches =
            vcpm::glob::glob_expand(fs::path(root_s), asset.from);
        if (matches.empty()) {
            std::fprintf(stderr,
                         "vcpm: error: install asset \"%s\": glob "
                         "matches nothing\n",
                         asset.from.c_str());
            return 1;
        }
        for (const auto& match : matches) {
            planned[asset.to + "/" + asset_rel(asset.from, match)] =
                fs::path(root_s) / match;
            is_app[asset.to + "/" + asset_rel(asset.from, match)] = false;
        }
    }

    // Copy every planned file into place. Symlinks stage AS LINKS — the
    // same relative target string carries over verbatim (the
    // byte-for-byte law); copy_file would flatten it to a regular file.
    for (const auto& [rel, src] : planned) {
        const fs::path dst = staging_root / rel;
        std::error_code ec;
        fs::create_directories(dst.parent_path(), ec);
        if (fs::is_symlink(src, ec)) {
            std::error_code rem;
            fs::remove(dst, rem); // a stale link (or file), if any
            std::error_code sec;
            fs::create_symlink(fs::read_symlink(src, ec), dst, sec);
            if (sec) {
                std::fprintf(stderr,
                             "vcpm: error: cannot stage symlink %s -> %s: %s\n",
                             dst.string().c_str(), src.string().c_str(),
                             sec.message().c_str());
                return 1;
            }
        } else {
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                std::fprintf(stderr, "vcpm: error: cannot stage %s -> %s: %s\n",
                             src.string().c_str(), dst.string().c_str(),
                             ec.message().c_str());
                return 1;
            }
        }
        if (is_app.count(rel) && is_app.at(rel)) {
            // 0755: the execute bit IS the contract for bin/.
            fs::permissions(dst, fs::perms::owner_all | fs::perms::group_read |
                                     fs::perms::group_exec |
                                     fs::perms::others_read |
                                     fs::perms::others_exec, ec);
            if (ec) {
                std::fprintf(stderr, "vcpm: error: cannot chmod %s: %s\n",
                             dst.string().c_str(), ec.message().c_str());
                return 1;
            }
        }
    }
    // THEN hash — every file is in place first. A staged symlink resolves
    // THROUGH its chain, and the sorted plan order lays links before their
    // targets; hashing mid-copy would hash air. The receipt's truth is the
    // product's truth, not the source's claim about it (and the hash
    // follows the link exactly as uninstall's verification will).
    nlohmann::json files = nlohmann::json::object();
    for (const auto& [rel, src] : planned) {
        const fs::path dst = staging_root / rel;
        std::ifstream in(dst, std::ios::binary);
        std::ostringstream bytes;
        bytes << in.rdbuf();
        files[rel] = vcpm::sha256::hex(bytes.str());
    }

    // The pkg-config export — every installed LIB target gets
    // <prefix>/lib/pkgconfig/<name>.pc: the ecosystem contract that lets a
    // NON-vcpm consumer compile+link against the staged library. Apps get
    // none: pkg-config is the library contract, not the app one. The .pc is
    // receipted below like every staged file (which is also why
    // uninstall removal is free: the receipt drives it).
    // The pkgconf 3.x law: every .pc carries a Version:. Undeclared -> 0.0.0
    // (the semver convention for "no version yet") — a Version-less .pc is
    // an invalid .pc, and an invalid .pc is invisible to the ecosystem.
    const std::string pc_version =
        m.version.empty() ? std::string("0.0.0") : m.version;
    size_t pcs = 0;
    for (const auto& name : m.install_targets) {
        const auto tgt = std::find_if(
            m.targets.begin(), m.targets.end(),
            [&](const vcpm::manifest::target& t) { return t.name == name; });
        if (tgt == m.targets.end() || tgt->type != "lib") continue;
        const fs::path pc_path =
            staging_root / "lib" / "pkgconfig" / (name + ".pc");
        std::error_code ec;
        fs::create_directories(pc_path.parent_path(), ec);
        std::ofstream out(pc_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         pc_path.string().c_str());
            return 1;
        }
        out << pkgconfig_pc_content(
            fs::absolute(pfx).lexically_normal().string(), name, pc_version);
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         pc_path.string().c_str());
            return 1;
        }
        // Hash what is actually on disk: same law as every staged file.
        std::ifstream in(pc_path, std::ios::binary);
        std::ostringstream bytes;
        bytes << in.rdbuf();
        files["lib/pkgconfig/" + name + ".pc"] =
            vcpm::sha256::hex(bytes.str());
        ++pcs;
    }

    // The receipt: <prefix>/share/<name>/.vcpm-receipt.json — every staged
    // file with its SHA-256. nlohmann objects are ordered maps: keys sorted,
    // dump byte-stable across installs and machines (same law as vcpm.lock).
    nlohmann::json doc = nlohmann::json::object();
    doc["files"] = std::move(files);
    const fs::path receipt_path = staging_root / "share" / m.name /
                                  ".vcpm-receipt.json";
    {
        std::error_code ec;
        fs::create_directories(receipt_path.parent_path(), ec);
        std::ofstream out(receipt_path, std::ios::binary | std::ios::trunc);
        out << doc.dump(2) << "\n";
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         receipt_path.string().c_str());
            return 1;
        }
    }
    std::printf("vcpm: staged %zu files to %s\n", planned.size() + pcs,
                staging_root.string().c_str());
    return 0;
}
} // namespace

// THE SYSTEM-FIRST PROBE (V2.2's first piece; V2.3 exported for the channel
// decision pass): does the host's OWN pkg-config resolve this dep? The
// environment rides as-is — no PKG_CONFIG_PATH injection (the vcpkg lane
// owns that; the host means the host). A missing pkg-config binary degrades
// to "not resolvable" — the vcpkg channel, the honest default, never a
// fabricated skip. The ONE probe the channel decision (and the provenance
// mirror) rides — install and doctor consult the same binary, never two.
bool host_pkg_config_resolves(const std::string& name) {
    const char* pc_env = std::getenv("PKG_CONFIG");
    const std::string pc =
        (pc_env && *pc_env != '\0') ? pc_env : "pkg-config";
    if (!have_command(pc)) return false;
    std::string captured;
    return capture_cmd(pc + " --exists '" + name + "'", captured) == 0;
}

// THE .pc -> PACKAGE BRIDGE (V2.2-R2): name the providing package of a
// dep's .pc through the host PM's file-owner query. The .pc is discovered
// through the host's own pkg-config (pcfiledir + <name>.pc — the same
// channel the system-first filter rides). Elevation-free, total, honest:
// "" on no answer (no PM, no file-owner query, unowned file, cold files
// db, unprobeable pcfiledir) — the caller notes the absence, never a
// fabricated provider. The per-PM parsing reads the PM's OWN words:
//   pacman -Qo  -> "<file> is owned by <pkg> <ver>"
//   dpkg -S     -> "<pkg>: <file>"
//   rpm -qf     -> "<pkg>" (the --qf %{NAME} answer, bare)
std::string pc_provider_package(const std::string& name) {
    // Discover the .pc through the host's pkg-config (the same binary the
    // system-first filter probes: PKG_CONFIG env wins, PATH fallback).
    const char* pc_env = std::getenv("PKG_CONFIG");
    const std::string pc =
        (pc_env && *pc_env != '\0') ? pc_env : "pkg-config";
    if (!have_command(pc)) return "";
    std::string dir;
    if (capture_cmd(pc + " --variable=pcfiledir '" + name + "'", dir) != 0)
        return ""; // the .pc cannot be discovered
    dir = trim(dir);
    if (dir.empty()) return "";
    const std::string pc_file = dir + "/" + name + ".pc";
    // The PM's file-owner query, parsed out of the PM's own words.
    const auto pm = vcpm::hostdeps::detect_package_manager();
    const std::string cmd =
        vcpm::hostdeps::pm_file_owner_command(pm, pc_file);
    if (cmd.empty()) return ""; // no PM, or the PM has no file-owner query
    std::string out;
    if (capture_cmd(cmd, out) != 0) return ""; // unowned / cold files db
    out = trim(out);
    if (out.empty()) return "";
    switch (pm) {
    case vcpm::hostdeps::PkgManager::Pacman: {
        // "<file> is owned by <pkg> <ver>"
        const std::string marker = "is owned by ";
        const size_t pos = out.find(marker);
        if (pos == std::string::npos) return "";
        std::string tok = out.substr(pos + marker.size());
        const size_t sp = tok.find_first_of(" \t\r\n");
        if (sp != std::string::npos) tok = tok.substr(0, sp);
        return trim(tok);
    }
    case vcpm::hostdeps::PkgManager::Apt: {
        // "dpkg -S" -> "<pkg>: <file>"; the name precedes the first ':'.
        const size_t colon = out.find(':');
        if (colon == std::string::npos) return "";
        return trim(out.substr(0, colon));
    }
    case vcpm::hostdeps::PkgManager::Dnf:
        // "rpm -qf --qf %{NAME}" -> the bare name.
        return out;
    default:
        return "";
    }
}

// THE PROVENANCE REPORT (V2.2-R1): the per-dep channel + version — the
// elevation-free query lane made visible. ONE CHANNEL LAW: the system
// branch mirrors the system-first filter EXACTLY (libs-form + features are
// vcpkg-channel concepts a host .pc cannot express). The versions ride
// EVIDENCE: the system version from the host's own pkg-config
// (--modversion), the vcpkg-channel version from the lock (the resolution
// history). An absent version degrades honestly ("(unpinned)" / a bare
// channel name) — never a fabricated one. The system line ALSO rides the
// V2.2-R2 bridge: the providing package, or an honest "(provider unknown)".
std::string dep_provenance(const std::string& name,
                           const vcpm::manifest::dep_spec& spec,
                           const vcpm::lockfile::model& lock,
                           const vcpm::channel_policy::rules& pol) {
    const std::string& kind = spec.source_kind;
    if (kind == "path") return name + ": path";
    if (kind == "git") {
        auto it = lock.git.find(name);
        if (it != lock.git.end() && !it->second.rev.empty())
            return name + ": git@" + it->second.rev;
        return name + ": git";
    }
    if (kind == "prebuilt") {
        auto it = lock.prebuilt.find(name);
        if (it != lock.prebuilt.end() && !it->second.version.empty())
            return name + ": prebuilt " + it->second.version;
        if (!spec.prebuilt_version.empty())
            return name + ": prebuilt " + spec.prebuilt_version;
        return name + ": prebuilt";
    }
    if (kind == "sdk") return name + ": sdk";
    if (kind == "registry") return name + ": registry";
    // The vcpkg-channel world. THE CHANNEL DECISION (V2.3): the channel
    // rides the SAME decision the install rides (channel_policy::decide),
    // driven by the resolution policy. doctor never prompts (empty accessor,
    // tty=false, ci=true), so an "ask" dep falls back per config. The
    // exemptions match the generated-manifest writer EXACTLY (libs-form +
    // features are vcpkg-channel concepts a host .pc cannot express).
    if (spec.libs.empty() && spec.features.empty()) {
        std::string err;
        const std::string ch = vcpm::channel_policy::decide(
            pol, name, host_pkg_config_resolves(name), g_use_vcpkg,
            /*stdin_is_tty=*/false, /*ci=*/true, {}, err);
        if (ch == "system") {
            const std::string ver = host_pkg_config_version(name);
            std::string line =
                name + ": system" +
                (ver.empty() ? std::string() : " " + ver);
            // THE BRIDGE (V2.2-R2): the providing package, or an honest
            // "(provider unknown)" — never a silent empty, never fabricated.
            const std::string provider = pc_provider_package(name);
            line += provider.empty() ? " (provider unknown)"
                                     : " (provided by " + provider + ")";
            return line;
        }
    }
    auto locked = lock.deps.find(name);
    if (locked != lock.deps.end())
        return name + ": vcpkg " + locked->second;
    return name + ": vcpkg (unpinned)";
}

// Render the preflight verdict. Install wants a terse fail-fast; doctor wants the
// full picture (verbose adds the satisfied line + the detected manager). Returns
// true when something is missing — the caller turns that into its exit code.
bool print_preflight(const vcpm::hostdeps::PreflightReport& report,
                     bool verbose) {
    if (verbose) {
        std::printf("vcpm: preflight: package manager: %s\n",
                    vcpm::hostdeps::pm_name(report.pm).c_str());
        if (!report.satisfied.empty()) {
            std::string joined;
            for (size_t i = 0; i < report.satisfied.size(); ++i) {
                if (i) joined += ", ";
                joined += report.satisfied[i];
            }
            std::printf("vcpm: preflight: satisfied: %s\n", joined.c_str());
        }
    }
    if (report.missing.empty()) return false;
    std::fprintf(stderr, "vcpm: error: %zu host prerequisite(s) missing:\n",
                 report.missing.size());
    for (const auto& m : report.missing) {
        std::fprintf(stderr, "vcpm:   - %s", m.capability.c_str());
        // V2.3-R2: THE EXACT COMMAND, SUGGEST-ONLY — pm_install_command builds
        // the copy-pasteable command for the detected manager (the PM law: the
        // query side is elevation-free and vcpm runs it; the install side needs
        // root, so vcpm only prints this). An empty command (unknown manager,
        // empty package list) prints nothing — the honest absence; the note
        // below covers the unknown-manager case.
        const std::string cmd =
            vcpm::hostdeps::pm_install_command(report.pm, m.suggestion);
        if (!cmd.empty())
            std::fprintf(stderr, "  (install: %s)", cmd.c_str());
        std::fputs("\n", stderr);
    }
    if (report.pm == vcpm::hostdeps::PkgManager::Unknown)
        std::fputs("vcpm: note: no known package manager detected; install the "
                   "missing prerequisites for your distro\n",
                   stderr);
    return true;
}

// The probe cache wraps both preflight paths identically — load (seed only
// when the OS key matches), probe, then re-key + save the fresh satisfied set.
// The cache is a PERFORMANCE layer: every failure to read or write is silence;
// no build ever breaks over cache I/O. Seeding suppresses probes, never
// fabricates report entries.
vcpm::hostdeps::PreflightReport run_preflight_cached(
    const std::string& plan_text, vcpm::hostdeps::PkgManager pm,
    const std::vector<vcpm::hostdeps::sysdep>& declared) {
    const std::string cache_path = vcpm::caps::cache_path();
    const std::string os = cache_path.empty() ? std::string()
                                              : vcpm::caps::os_key();
    std::vector<std::string> seeded;
    if (!cache_path.empty()) {
        const auto cache = vcpm::caps::cache_load(cache_path);
        if (cache.os == os) seeded = cache.satisfied; // key match or bust
    }
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan_text, pm, declared, seeded);
    if (!cache_path.empty()) {
        auto names = report.satisfied;
        std::sort(names.begin(), names.end()); // deterministic bytes
        vcpm::caps::cache_save(cache_path, {os, names});
    }
    return report;
}

// Author the generated .dependencies/vcpkg.json — the ONE file vcpm writes for
// vcpkg. Shared by install and doctor so the dry-run oracle sees one channel,
// never two that can drift. A dep name that can never be a vcpkg package
// (underscore, uppercase, punctuation — diesel's gtest_main) is filtered from the
// install channel and rides the pkg-config channel only; features ride vcpkg's
// own object form; libs-form deps enter as bare names.
//
// WIRE LAW — every string dep rides BARE. The `name@spec` form is
// dead (vcpkg rejects it outright as "not a valid package name"). An
// EXPLICIT spec resolves against the registry's version DB and pins via
// `overrides` + `builtin-baseline` — the only wire format real vcpkg
// accepts (every version constraint, overrides included, demands a
// builtin-baseline); the baseline is a runtime probe of the registry's HEAD
// (VCPKG_ROOT), never hardcoded. THREE-STATE
// PROBE LAW: unprobeable registry -> honest degradation (bare names + a
// note, never a failure); probeable but unsatisfiable -> death, naming the
// spec. A PERMISSIVE spec stays pinned by the lock when one exists:
// the manifest is intent, the lock is history.
bool write_generated_vcpkg_manifest(
    const vcpm::manifest::model& m, const fs::path& deps_dir,
    const std::map<std::string, std::string>& lock_deps,
    const std::set<std::string>& system_channel) {
    const std::string baseline = probe_registry_baseline();
    const bool db_ok = version_db_probeable(baseline);
    nlohmann::json gen;
    gen["name"] = m.name;
    nlohmann::json dep_arr = nlohmann::json::array();
    nlohmann::json overrides = nlohmann::json::array();
    size_t unpinned_locked = 0; // locked deps that WOULD have pinned
    size_t degraded_specs = 0;  // explicit specs that rode bare (no DB)
    std::vector<std::string> unresolved; // probeable-DB deaths, spec named
    for (const auto& kv : m.deps) { // map: sorted → deterministic
        if (!is_vcpkg_package_name(kv.first)) {
            std::fprintf(stderr,
                         "vcpm: note: dep \"%s\" is not a valid vcpkg "
                         "package name (lowercase alphanumeric+hyphens); "
                         "resolved via the pkg-config channel only\n",
                         kv.first.c_str());
            continue;
        }
        // THE CHANNEL SLICE (V2.3): a dep the CHANNEL DECISION sent to the
        // system channel rides the pkg-config channel ONLY — vcpm never asks
        // vcpkg for a port the host already provides (the curl case: the port
        // is `curl`, the module is `libcurl`, and the host has it). The
        // decision (channel_policy::decide) already weighed --use-vcpkg, the
        // resolution policy, and the host probe; the writer is TOLD, never
        // re-probes (ONE CHANNEL LAW, never two that drift). Two exemptions,
        // both vcpkg-channel concepts a host .pc cannot express: libs-form
        // deps (they ARE the vcpkg channel, resolution.cpp's libs law) and
        // features deps (features say what VCPKG BUILDS; a host .pc carries
        // no features) — the decision pass never admits them to the set, so
        // the guard stands as defense in depth.
        if (kv.second.libs.empty() && kv.second.features.empty() &&
            system_channel.count(kv.first)) {
            // THE PROVENANCE (V2.2-R1): the system channel's version rides
            // the note — the elevation-free query lane made visible. An
            // unprobeable version degrades to the bare channel fact.
            const std::string ver = host_pkg_config_version(kv.first);
            std::string ver_note;
            if (!ver.empty()) ver_note = " (system " + ver + ")";
            std::fprintf(stderr,
                         "vcpm: note: dep \"%s\" resolves via the host "
                         "pkg-config%s; pkg-config channel only (no vcpkg "
                         "install)\n",
                         kv.first.c_str(), ver_note.c_str());
            continue;
        }
        if (!kv.second.features.empty()) {
            nlohmann::json d;
            d["name"] = kv.first;
            nlohmann::json feats = nlohmann::json::array();
            for (const auto& f : kv.second.features) feats.push_back(f);
            d["features"] = std::move(feats);
            dep_arr.push_back(std::move(d));
            continue;
        }
        std::string spec =
            kv.second.libs.empty() ? normalize_spec(kv.second.spec)
                                   : std::string();
        if (!spec.empty()) {
            // An explicit spec resolves against the version DB —
            // resolve-or-die under a probeable DB; honest degrade without one.
            if (db_ok) {
                const std::string pin =
                    resolve_spec_against_db(spec, read_version_db(kv.first));
                if (pin.empty()) {
                    unresolved.push_back(
                        "vcpm: error: dep \"" + kv.first + "\": spec \"" +
                        spec + "\" resolves to no version in the registry "
                        "version database");
                } else {
                    nlohmann::json ov;
                    ov["name"] = kv.first;
                    ov["version"] = pin;
                    overrides.push_back(std::move(ov));
                }
            } else {
                ++degraded_specs; // honest degradation, noted below
            }
        } else {
            // A permissive spec stays pinned by the
            // lock when one exists and the baseline is probeable.
            const auto locked = lock_deps.find(kv.first);
            if (locked != lock_deps.end()) {
                if (!baseline.empty()) {
                    nlohmann::json ov;
                    ov["name"] = kv.first;
                    ov["version"] = locked->second;
                    overrides.push_back(std::move(ov));
                } else {
                    ++unpinned_locked; // rode bare — noted below
                }
            }
        }
        dep_arr.push_back(kv.first); // Wire law: BARE, always
    }
    gen["dependencies"] = dep_arr;
    if (!overrides.empty()) {
        gen["overrides"] = std::move(overrides);
        gen["builtin-baseline"] = baseline;
    }
    // Honest degradation, never a footgun — both notes name the needle
    // ("no probeable registry"), so every oracle greps the same truth.
    if (unpinned_locked > 0) {
        std::fprintf(stderr,
                     "vcpm: note: %zu locked dep(s) resolved permissively: no "
                     "probeable registry (VCPKG_ROOT) to pin against\n",
                     unpinned_locked);
    }
    if (degraded_specs > 0) {
        std::fprintf(stderr,
                     "vcpm: note: %zu explicit spec(s) rode as bare names: no "
                     "probeable registry (VCPKG_ROOT) to pin against\n",
                     degraded_specs);
    }
    // Three-state law, third state: a probeable DB that cannot satisfy a
    // spec is DEATH — naming the spec, before any artifact is written.
    // Resolve-or-die; never a silent permissive fallthrough.
    if (!unresolved.empty()) {
        for (const auto& e : unresolved)
            std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    std::ofstream out(deps_dir / "vcpkg.json",
                      std::ios::binary | std::ios::trunc);
    out << gen.dump(2) << "\n";
    return static_cast<bool>(out);
}

// THE CHANNEL PROMPT (V2.3): the question rides stdout (flushed), the answer
// reads stdin. EOF = decline (the fallback stands — never a block). The answer
// is trimmed + lowercased (lenient: "S", " v " all ride). This is the real
// stdin face of channel_policy::decide's injected prompt accessor.
static std::string channel_stdin_prompt(const std::string& dep) {
    std::printf("vcpm: dep \"%s\": use system or vcpkg channel? [s/v] ",
                dep.c_str());
    std::fflush(stdout);
    char buf[4096];
    if (!std::fgets(buf, sizeof buf, stdin)) return ""; // EOF = decline
    std::string ans = buf;
    while (!ans.empty() && (ans.back() == '\r' || ans.back() == '\n' ||
                            ans.back() == ' ' || ans.back() == '\t'))
        ans.pop_back();
    const size_t b = ans.find_first_not_of(" \t");
    if (b != std::string::npos) ans = ans.substr(b);
    for (auto& c : ans)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ans;
}

int cmd_install(int argc, char** argv) {
    // The axis is stripped FIRST — the same law execute/compdb ride:
    // --target is a known citizen here, not an "unknown flag". The silent-
    // native window (install ignoring VCPM_TARGET) closes with the wire law.
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    // Positional args: an optional manifest path (default vcpm.json) plus
    // flags. Flags may appear anywhere; the first non-flag token is the
    // manifest, matching the prior lenient contract.
    bool preflight = true;
    std::string manifest;
    std::string prefix;   // Staging destination ("" = deps-only contract)
    std::string destdir;  // The fakeroot prefix for staged files
    bool dry_run = false; // Announce the plan, write NOTHING
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--no-preflight") {
            preflight = false;
        } else if (a == "--prefix") {
            if (++i >= args.size()) {
                std::fputs("vcpm: error: flag '--prefix' requires a value\n",
                           stderr);
                return 1;
            }
            prefix = args[i];
        } else if (a.rfind("--prefix=", 0) == 0) {
            prefix = std::string(a.substr(9));
            if (prefix.empty()) {
                std::fputs("vcpm: error: flag '--prefix' requires a value\n",
                           stderr);
                return 1;
            }
        } else if (a == "--destdir") {
            if (++i >= args.size()) {
                std::fputs("vcpm: error: flag '--destdir' requires a value\n",
                           stderr);
                return 1;
            }
            destdir = args[i];
        } else if (a.rfind("--destdir=", 0) == 0) {
            destdir = std::string(a.substr(10));
            if (destdir.empty()) {
                std::fputs("vcpm: error: flag '--destdir' requires a value\n",
                           stderr);
                return 1;
            }
        } else if (a == "--dry-run") {
            dry_run = true;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);

    // Path deps are consumed in place. The merge runs BEFORE the
    // channel contract is consulted: a path-only manifest has NO vcpkg-
    // channel deps (hermetic install answers "nothing to install" without
    // ever touching vcpkg), and the generated vcpkg.json never leaks a
    // path-dep name as a port name.
    auto merged = vr.manifest;
    const bool had_path_deps = std::any_of(
        vr.manifest.deps.begin(), vr.manifest.deps.end(),
        [](const auto& kv) { return kv.second.source_kind == "path"; });

    // When-block deps fold into the project-GLOBAL dep map here,
    // BEFORE any channel contract is consulted: the bypass check below sees
    // exactly what the build will resolve, and the generated wire names
    // exactly that. FIRST-WINS (merge_path_deps's law): the manifest's own
    // top-level declaration stands; a matching block only ADDS names the
    // project has not already constrained.
    merge_when_blocks(merged, current_platform_identity());

    // THE BYPASS LAW — a profile declaring "vcpkg_triplet": "none"
    // bypasses vcpkg; vcpkg-channel deps (string specs) have no resolver
    // under that law, so they die HERE, naming the field — before any
    // artifact is written (resolution dies first, the law). Path/git
    // deps are unaffected: they ride their own channels.
    if (g_target_axis && g_target.vcpkg_triplet == "none") {
        std::size_t vcpkg_channel = 0;
        for (const auto& kv : merged.deps)
            if (kv.second.source_kind.empty()) ++vcpkg_channel;
        if (vcpkg_channel != 0) {
            std::fprintf(stderr,
                         "vcpm: error: --target profile declares \"vcpkg_"
                         "triplet\": \"none\" (the vcpkg bypass) but the "
                         "manifest declares %zu vcpkg-channel dep%s; deps "
                         "need a resolver — give the profile a vcpkg_triplet, "
                         "or declare these deps as path/git\n",
                         vcpkg_channel, vcpkg_channel == 1 ? "" : "s");
            return 1;
        }
    }

    // Absolute root WITHOUT symlink resolution: the invocation contract pins
    // absolute paths; fs::canonical would rewrite the caller's truth, fs::absolute
    // preserves it. The lock is read FIRST (fail fast: a corrupt vcpm.lock dies
    // at parse time, before any artifact is born — the total-parser law extends
    // to the lock), and the git channel resolves BEFORE the vcpkg-channel
    // contract is consulted: a git-only manifest installs without vcpkg ever
    // entering the picture.
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    vcpm::lockfile::model lock_model;
    if (!read_lockfile(root, lock_model)) return 1;
    std::map<std::string, vcpm::lockfile::git_pin> git_pins;
    // The transitive graph export — the merger's package edges,
    // keyed by cache name. The lock write attaches them to the git pins.
    std::map<std::string, std::vector<std::string>> graph;
    // Registry deps forward FIRST — a vcpm-git one lowers to git-kind
    // (the clone/pin/lock/lowering machinery applies unchanged), a vcpkg-kind
    // one lowers to the vcpkg channel under its package name.
    if (!resolve_registry_deps(merged, manifest)) return 1;
    if (!resolve_git_deps(merged, manifest, root, lock_model, git_pins))
        return 1;
    // THE PREBUILT CHANNEL — fetched + verified + erased HERE,
    // BEFORE merge_path_deps (whose honest refusal would die on the kind).
    // The lock feeds the contradiction law; the verified pins
    // return through pins_out for the lock write.
    bool had_prebuilt_deps = false;
    std::map<std::string, vcpm::lockfile::prebuilt_pin> prebuilt_pins;
    if (!resolve_prebuilt_deps(merged.deps, deps_dir, had_prebuilt_deps,
                               &lock_model, &prebuilt_pins))
        return 1;
    if (!merge_path_deps(merged, manifest, nullptr, &lock_model, &git_pins,
                         current_platform_identity(), &graph))
        return 1;

    // THE INSTALL CONSUMPTION LAW — sdk-kind deps are erased from
    // the install map BEFORE the channel contract is consulted: the vendor
    // channel is not vcpkg's jurisdiction (the channel-independence law,
    // on EVERY entry point). The generated vcpkg.json never leaks a sdk-dep
    // name as a port name — the path-dep law's own posture ("the generated
    // vcpkg.json never leaks a path-dep name as a port name").
    bool had_sdk_deps = false;
    for (auto it = merged.deps.begin(); it != merged.deps.end();) {
        if (it->second.source_kind == "sdk") {
            had_sdk_deps = true;
            it = merged.deps.erase(it);
        } else {
            ++it;
        }
    }

    // Prefix staging — explicit intent only. The --prefix flag is
    // intent that MUST be answered honestly (no install block → error);
    // VCPM_PREFIX is ambient staging intent: it upgrades a bare
    // install to staging ONLY when the manifest declares an install block —
    // an env var can never turn a successful deps-only contract into an
    // error.
    bool prefix_from_flag = !prefix.empty();
    if (prefix.empty()) {
        if (const char* env = std::getenv("VCPM_PREFIX"); env && *env)
            prefix = env;
    }
    // --destdir without a prefix stages nothing — the flag is intent
    // that must be answered honestly (the dry-run pairing's law, one octave
    // down): a fakeroot with no target is a lie.
    if (!destdir.empty() && prefix.empty()) {
        std::fputs("vcpm: error: flag '--destdir' needs '--prefix <dir>' "
                   "(or VCPM_PREFIX)\n",
                   stderr);
        return 1;
    }
    if (prefix.empty() && dry_run) {
        std::fputs("vcpm: error: no prefix given; pass --prefix <dir> "
                   "or set VCPM_PREFIX\n",
                   stderr);
        return 1;
    }
    if (!prefix.empty()) {
        if (!vr.manifest.has_install) {
            // The flag is explicit intent: answer it honestly. The env var
            // is ambient: fall through to the deps-only contract — UNLESS
            // --dry-run was asked, which promises zero writes and must
            // never fall through to real work.
            if (prefix_from_flag || dry_run) {
                std::fputs("vcpm: error: manifest declares no \"install\" "
                           "block; nothing to stage\n",
                           stderr);
                return 1;
            }
        } else {
            // $DESTDIR DEFAULTS --destdir — the
            // packager's env owns the staging root without the flag. The
            // FLAG still wins; the ambient twin fills ONLY the void, and
            // only when staging actually happens (a bare deps-only install
            // in a DESTDIR shell is NOT a staging intent — the pairing law
            // stays flag-only).
            std::string staging_destdir = destdir;
            if (staging_destdir.empty()) {
                if (const char* e = std::getenv("DESTDIR");
                    e != nullptr && *e != '\0')
                    staging_destdir = e;
            }
            return stage_project(vr.manifest, manifest, prefix,
                                 staging_destdir, dry_run);
        }
    }

    if (merged.deps.empty()) {
        // The lock is born from the git pins AND/OR the
        // verified prebuilt pins, and vcpkg never enters the picture
        // (hermetic-PATH law). A failed install never reaches here: no
        // phantom locks.
        if (!git_pins.empty() || !prebuilt_pins.empty()) {
            vcpm::lockfile::model lock;
            lock.git = git_pins;
            lock.prebuilt = prebuilt_pins;
            // The v2 edges — the transitive graph's demands ride
            // the pins (the writer's conditional law: edges -> version 2,
            // no edges -> byte-identical v1).
            for (auto& kv : lock.git) {
                const auto g = graph.find(kv.first);
                if (g != graph.end()) kv.second.deps = g->second;
            }
            if (!vcpm::lockfile::write(root / "vcpm.lock", lock)) {
                std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                             (root / "vcpm.lock").string().c_str());
                return 1;
            }
            if (!git_pins.empty())
                std::printf("vcpm: installed %zu git dependenc%s\n",
                            git_pins.size(),
                            git_pins.size() == 1 ? "y" : "ies");
            else
                std::printf("vcpm: installed %zu prebuilt dependenc%s\n",
                            prebuilt_pins.size(),
                            prebuilt_pins.size() == 1 ? "y" : "ies");
            return 0;
        }
        if (had_path_deps || had_sdk_deps || had_prebuilt_deps)
            std::printf("vcpm: no vcpkg-channel dependencies; nothing to "
                        "install\n");
        else
            std::printf("vcpm: no dependencies declared; nothing to install\n");
        return 0;
    }
    if (!have_command("vcpkg")) {
        std::fputs("vcpm: error: vcpkg not found on PATH\n", stderr);
        return 1;
    }

    // THE CHANNEL DECISION PASS (V2.3): per eligible dep (a bare string spec
    // — libs-form + features are vcpkg-channel concepts the decision never
    // touches, and non-vcpkg kinds rode their own channels above), decide
    // system vs vcpkg via channel_policy::decide. THE ASK FLOWS ride HERE
    // (TTY prompt / non-TTY fallback — a non-interactive run never hangs).
    // The decisions feed the generated-manifest writer (the skip set) + the
    // lock hygiene below (ONE CHANNEL LAW, never two that drift).
    auto pol_result =
        vcpm::channel_policy::load((root / ".vcpmrc").string());
    if (!pol_result.ok) {
        for (const auto& e : pol_result.errors)
            std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());
        return 1;
    }
    const bool stdin_tty = ::isatty(::fileno(stdin)) != 0;
    const char* ci_env = std::getenv("CI");
    const bool ci = ci_env != nullptr && *ci_env != '\0';
    std::set<std::string> system_channel;
    for (const auto& kv : merged.deps) {
        if (!kv.second.source_kind.empty()) continue; // own channel
        if (!kv.second.libs.empty() || !kv.second.features.empty()) continue;
        std::string err;
        const std::string ch = vcpm::channel_policy::decide(
            pol_result.r, kv.first, host_pkg_config_resolves(kv.first),
            g_use_vcpkg, stdin_tty, ci, channel_stdin_prompt, err);
        if (ch.empty()) {
            std::fprintf(stderr, "vcpm: error: %s\n", err.c_str());
            return 1;
        }
        if (ch == "system") system_channel.insert(kv.first);
    }

    // 1. The generated manifest: the only file vcpm authors for vcpkg.
    fs::create_directories(deps_dir, ec);
    if (ec) {
        std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                     deps_dir.string().c_str(), ec.message().c_str());
        return 1;
    }
    if (!write_generated_vcpkg_manifest(merged, deps_dir, lock_model.deps,
                                        system_channel)) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                      (deps_dir / "vcpkg.json").string().c_str());
        return 1;
    }

    // 2. vcpkg install: cwd = .dependencies/, project-local binary cache.
    //    Real vcpkg REQUIRES the cache dir to exist (it exits 1 when
    //    VCPKG_DEFAULT_BINARY_CACHE names a missing path). Create it here, not by luck.
    fs::create_directories(deps_dir / "binary-cache", ec);
    if (ec) {
        std::fprintf(stderr, "vcpm: error: cannot create binary cache %s: %s\n",
                     (deps_dir / "binary-cache").string().c_str(),
                     ec.message().c_str());
        return 1;
    }

    // 2b. Preflight: fail fast BEFORE vcpkg builds anything when a host
    //     prerequisite the resolved graph demands is missing. --no-preflight
    //     is the escape hatch; a failing dry-run defers to the real install.
    //     Plugin sysdeps join the declared set — appended AFTER the
    //     manifest-declared ones, in plugin invocation order (target-name
    //     sorted). --no-preflight skips plugin invocation entirely: install
    //     needs no plugin output, and the build path gates its own.
    std::vector<vcpm::hostdeps::sysdep> declared =
        merged.system_dependencies;
    if (preflight) {
        const auto pr = resolve_plugins(merged, root_s, {});
        if (!pr.errors.empty()) {
            report_plugin_errors(manifest, pr.errors);
            return 1;
        }
        for (const auto& plan : pr.plans)
            for (const auto& cap : plan.system_dependencies)
                declared.push_back({cap, {}}); // capability form: empty packages
    }
    if (install_preflight(deps_dir, preflight, declared) != 0)
        return 1;

    // THE TRIPLET WIRE LAW — the profile's vcpkg_triplet names the
    // triplet vcpkg builds for; undeclared leaves the wire silent (vcpkg's
    // own default decides, vcpm discovers exactly one); "none" never rides
    // the wire (the bypass refusal above already died on vcpkg-channel deps;
    // this is belt-and-suspenders — the sentinel is not a triplet, ever).
    std::string triplet_switch;
    if (g_target_axis && !g_target.vcpkg_triplet.empty() &&
        g_target.vcpkg_triplet != "none")
        triplet_switch = " --triplet='" + g_target.vcpkg_triplet + "'";
    const std::string cmd =
        "cd '" + deps_dir.string() + "' && VCPKG_DEFAULT_BINARY_CACHE='" +
        (deps_dir / "binary-cache").string() + "' vcpkg install" +
        triplet_switch;
    int status = std::system(cmd.c_str());
    const int code =
        (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : 1;
    if (code != 0) return code;

    // 3. Triplet policy: vcpkg decides the triplet; vcpm discovers exactly one.
    //    Multiple triplets is an honest error, never a guess.
    const std::vector<std::string> triplets =
        scan_triplets((deps_dir / "vcpkg_installed").string());
    if (triplets.size() != 1) {
        std::fprintf(stderr,
                     "vcpm: error: expected exactly one triplet under "
                     ".dependencies/vcpkg_installed/, found %zu\n",
                     triplets.size());
        return 1;
    }

    // 4. Normalize: .dependencies/installed/<triplet> → symlink into
    //    vcpkg_installed/. Idempotent: an existing symlink is replaced, and
    //    only .dependencies/ is ever touched.
    const fs::path installed = deps_dir / "installed";
    fs::create_directories(installed, ec);
    const fs::path link = installed / triplets[0];
    std::error_code ec2;
    if (fs::is_symlink(link, ec2)) fs::remove(link, ec2);
    fs::create_symlink(fs::path("..") / "vcpkg_installed" / triplets[0],
                       link, ec2);
    if (ec2) {
        std::fprintf(stderr, "vcpm: error: cannot create symlink %s: %s\n",
                     link.string().c_str(), ec2.message().c_str());
        return 1;
    }

    // 5. The lockfile is born from evidence: vcpkg's status file is the ground
    //    truth of what resolved; the lock records the project's declared,
    //    vcpkg-channel deps ONLY (top-level only — vcpkg's own tooling is
    //    vcpkg's history, not ours). The git channel rides the SAME lock, from
    //    git's own HEAD evidence. Deterministic write. A failed install never
    //    reaches here: no phantom history.
    {
        vcpm::lockfile::model lock;
        std::error_code sec;
        const fs::path status =
            deps_dir / "vcpkg_installed" / "vcpkg" / "status";
        if (fs::exists(status, sec)) {
            std::ifstream sin(status, std::ios::binary);
            std::ostringstream ss;
            ss << sin.rdbuf();
            const auto resolved =
                vcpm::lockfile::extract_from_status(ss.str());
            for (const auto& kv : merged.deps) {
                if (!is_vcpkg_package_name(kv.first)) continue;
                // THE LOCK-HYGIENE LAW (V2.2, V2.3): a dep the CHANNEL
                // DECISION sent to the system channel rides the pkg-config
                // channel — it NEVER rides the lock, even when vcpkg's status
                // file knows it from a past install. The lock is the
                // RESOLUTION history, and the resolution is the system channel
                // now: pinning it would claim a vcpkg provenance that never
                // happened. THE SET IS THE DECISION PASS'S (ONE CHANNEL LAW):
                // the lock mirrors the generated-manifest writer EXACTLY —
                // both read `system_channel`, never re-probe. The exemptions
                // (libs-form + features) are vcpkg-channel concepts a host
                // .pc cannot express; the decision pass never admits them:
                // one channel, two writers, never drift.
                if (kv.second.libs.empty() && kv.second.features.empty() &&
                    system_channel.count(kv.first))
                    continue;
                const auto it = resolved.find(kv.first);
                if (it != resolved.end()) lock.deps[kv.first] = it->second;
            }
        }
        lock.git = git_pins;
        // The verified prebuilt pins ride the SAME lock (the
        // vcpkg + prebuilt mixed project's evidence, one document).
        lock.prebuilt = prebuilt_pins;
        // The v2 edges — the transitive graph's demands ride the
        // pins (the writer's conditional law: edges -> version 2, no edges
        // -> byte-identical v1).
        for (auto& kv : lock.git) {
            const auto g = graph.find(kv.first);
            if (g != graph.end()) kv.second.deps = g->second;
        }
        if (!vcpm::lockfile::write(root / "vcpm.lock", lock)) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         (root / "vcpm.lock").string().c_str());
            return 1;
        }
    }
    // THE INSTALL-TIME GRAPH CACHE. depend-info resolves the
    // generated manifest's FULL transitive closure (manifest mode: cwd
    // .dependencies/, NO port args — per-port args die in
    // manifest mode; the bare `depend-info --format=json` resolves the
    // manifest's OWN graph). We normalize it into the cache the license
    // gate + the full-closure SBOM read: {"graphVersion":1,"packages":{name:
    // {version,license,deps}}}. THE HONOR LAW: depend-info needs a probeable
    // registry (VCPKG_ROOT); when it is absent the call fails and we degrade
    // honestly — no cache, no fabricated edges, the install still succeeds.
    // stdout is captured ALONE: the JSON is data, stderr flows to the terminal
    // and never poisons the parse (the doctor's capture folds stderr for its
    // prose-tolerant parser; the cache's parser is not tolerant).
    {
        std::string di_out;
        int di_code = -1;
        const std::string di_cmd =
            "cd '" + deps_dir.string() +
            "' && vcpkg depend-info --format=json";
        FILE* p = popen(di_cmd.c_str(), "r");
        if (p) {
            char buf[4096];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, p)) > 0)
                di_out.append(buf, n);
            const int st = pclose(p);
            di_code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
        }
        if (di_code == 0 && !di_out.empty()) {
            const auto pr = vcpm::json::parse(di_out, "depend-info");
            if (pr.ok && pr.value.is_object()) {
                nlohmann::json packages = nlohmann::json::object();
                for (auto it = pr.value.begin(); it != pr.value.end(); ++it) {
                    const auto& entry = it.value();
                    if (!entry.is_object()) continue;
                    if (!entry.contains("name") || !entry["name"].is_string())
                        continue;
                    const std::string name = entry["name"].get<std::string>();
                    if (name.empty()) continue;
                    nlohmann::json node = nlohmann::json::object();
                    std::string version;
                    if (entry.contains("version") &&
                        entry["version"].is_string())
                        version = entry["version"].get<std::string>();
                    if (entry.contains("port-version") &&
                        entry["port-version"].is_number_integer()) {
                        const int pv = entry["port-version"].get<int>();
                        if (pv > 0 && !version.empty())
                            version += "#" + std::to_string(pv);
                    }
                    node["version"] = version;
                    std::string license;
                    if (entry.contains("license") &&
                        entry["license"].is_string())
                        license = entry["license"].get<std::string>();
                    node["license"] = license;
                    nlohmann::json deps = nlohmann::json::array();
                    if (entry.contains("dependencies") &&
                        entry["dependencies"].is_array()) {
                        for (const auto& d : entry["dependencies"]) {
                            std::string dn;
                            if (d.is_object() && d.contains("name") &&
                                d["name"].is_string())
                                dn = d["name"].get<std::string>();
                            else if (d.is_string())
                                dn = d.get<std::string>();
                            if (!dn.empty()) deps.push_back(dn);
                        }
                    }
                    node["deps"] = deps;
                    packages[name] = node;
                }
                nlohmann::json cache;
                cache["graphVersion"] = 1;
                cache["packages"] = packages;
                std::ofstream gout((deps_dir / "vcpm-graph.json").string(),
                                   std::ios::binary);
                if (gout) gout << cache.dump();
            }
        }
        // Honest degrade: every failure path above leaves NO cache; the install
        // continues (the gate degrades to the top-level walk without it,
        // exactly as before — the honor law never fabricates an edge).
    }
    std::printf("vcpm: installed deps for triplet %s\n", triplets[0].c_str());
    if (!git_pins.empty())
        std::printf("vcpm: installed %zu git dependenc%s\n", git_pins.size(),
                    git_pins.size() == 1 ? "y" : "ies");
    return 0;
}

// --- Uninstall — the receipt is the contract --------------------------
//
// `vcpm uninstall --prefix <dir> [vcpm.json]` removes exactly what the
// receipt can PROVE is ours: every file listed in
// <prefix>/share/<name>/.vcpm-receipt.json is removed iff its on-disk
// SHA-256 matches the recorded hash. Tampered files are KEPT (we delete
// only what we can prove), a warning names them, the exit is nonzero, and
// the receipt survives so the uninstall can be retried. Foreign files
// dropped into staged dirs survive and block their dir's pruning. Empty
// dirs are pruned bottom-up, never above the prefix root (the prefix
// itself always survives — it may host other projects' trees). No receipt
// is an honest error: a wrong prefix must not fake a win.

int cmd_uninstall(int argc, char** argv) {
    std::string manifest;
    std::string prefix;
    for (int i = 0; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--prefix") {
            if (++i >= argc) {
                std::fputs("vcpm: error: flag '--prefix' requires a value\n",
                           stderr);
                return 1;
            }
            prefix = argv[i];
        } else if (a.rfind("--prefix=", 0) == 0) {
            prefix = std::string(a.substr(9));
            if (prefix.empty()) {
                std::fputs("vcpm: error: flag '--prefix' requires a value\n",
                           stderr);
                return 1;
            }
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";
    if (prefix.empty()) {
        if (const char* env = std::getenv("VCPM_PREFIX"); env && *env)
            prefix = env;
    }
    if (prefix.empty()) {
        std::fputs("vcpm: error: no prefix given; pass --prefix <dir> "
                   "or set VCPM_PREFIX\n",
                   stderr);
        return 1;
    }

    // The manifest tells us WHICH project (its name keys the receipt dir).
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const std::string name = vr.manifest.name; // schema: required, non-empty

    const fs::path receipt_path =
        fs::path(prefix) / "share" / name / ".vcpm-receipt.json";
    std::error_code ec;
    if (!fs::exists(receipt_path, ec)) {
        std::fprintf(stderr,
                     "vcpm: error: no receipt at %s; nothing to uninstall\n",
                     receipt_path.string().c_str());
        return 1;
    }
    std::ifstream rin(receipt_path, std::ios::binary);
    std::ostringstream rbytes;
    rbytes << rin.rdbuf();
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(rbytes.str());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "vcpm: error: receipt %s is not valid JSON: %s\n",
                     receipt_path.string().c_str(), e.what());
        return 1;
    }
    if (!doc.contains("files") || !doc["files"].is_object()) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s has no \"files\" map\n",
                     receipt_path.string().c_str());
        return 1;
    }

    // Hash-verified removal: per-file, not all-or-nothing.
    std::vector<fs::path> hosted_dirs;
    std::size_t removed = 0, kept = 0;
    for (auto it = doc["files"].begin(); it != doc["files"].end(); ++it) {
        const std::string rel = it.key();
        const fs::path p = fs::path(prefix) / rel;
        if (!fs::exists(p, ec)) continue; // already gone: nothing to prove
        if (!it.value().is_string()) { // tampered receipt: keep, don't guess
            std::fprintf(stderr,
                         "vcpm: warning: kept %s (receipt value not a string)\n",
                         rel.c_str());
            ++kept;
            continue;
        }
        std::ifstream fin(p, std::ios::binary);
        std::ostringstream bytes;
        bytes << fin.rdbuf();
        if (vcpm::sha256::hex(bytes.str()) != it.value().get<std::string>()) {
            std::fprintf(stderr,
                         "vcpm: warning: kept %s (hash mismatch — not "
                         "provably ours)\n",
                         rel.c_str());
            ++kept;
            continue;
        }
        fs::remove(p, ec);
        if (ec) {
            std::fprintf(stderr, "vcpm: error: cannot remove %s: %s\n",
                         p.string().c_str(), ec.message().c_str());
            return 1;
        }
        ++removed;
        hosted_dirs.push_back(p.parent_path());
    }

    // The receipt goes only with a COMPLETE uninstall (kept files mean the
    // receipt must survive for a retry).
    const bool complete = (kept == 0);
    if (complete) {
        fs::remove(receipt_path, ec);
        if (ec) {
            std::fprintf(stderr, "vcpm: error: cannot remove %s: %s\n",
                         receipt_path.string().c_str(), ec.message().c_str());
            return 1;
        }
        hosted_dirs.push_back(receipt_path.parent_path());
    }

    // Bottom-up prune of the dirs that hosted removed files — never above
    // the prefix root, never a non-empty dir.
    for (const auto& d0 : hosted_dirs) {
        fs::path dir = d0;
        while (!dir.empty() && dir != fs::path(prefix)) {
            if (!fs::is_directory(dir, ec)) break;
            fs::directory_iterator it(dir, ec), end;
            if (it != end) break; // non-empty: foreign files live here
            fs::remove(dir, ec);
            if (ec) break;
            dir = dir.parent_path();
        }
    }

    if (complete) {
        std::printf("vcpm: removed %zu files from %s\n", removed,
                    prefix.c_str());
        return 0;
    }
    std::fprintf(stderr,
                 "vcpm: %zu file(s) kept (hash mismatch); receipt retained "
                 "at %s\n",
                 kept, receipt_path.string().c_str());
    return 1;
}
} // namespace vcpm::cli
