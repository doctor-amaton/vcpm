// src/vcpm/main.cpp — the vcpm CLI.
//
// Verbs (contract pinned by tests/test_v1_manifest.cpp + test_v2_ninja.cpp
// + test_v3_install.cpp):
//   --help / -h        usage, exit 0
//   validate <file>     parse + schema-check; exit 0/1, path:line:col: error:
//   install [vcpm.json] fetch + build top-level deps into .dependencies/ via
//                       vcpkg; normalize the triplet; propagate vcpkg's exit
//   build [vcpm.json]   generate .build/build.ninja, run ninja, propagate exit
//   test [vcpm.json]    build, then run the "test" script (tail -n 40)
//   run [vcpm.json]     build, then run the "start" script
//
// The CLI owns the origin name in diagnostics; the parser owns totality; the
// emitter owns the ninja text. Link flags for top-level deps come from
// pkg-config (V3 law): PKG_CONFIG_PATH pointed at
// .dependencies/installed/<triplet>/lib/pkgconfig, queried per dep at
// generation time. Semantics in, flags out.
#include "vcpm/caps_cache.hpp"
#include "vcpm/compdb.hpp"
#include "vcpm/config.hpp"
#include "vcpm/dep_graph.hpp"
#include "vcpm/export_ir.hpp"
#include "vcpm/template.hpp"
#include "vcpm/glob.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/licenses.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "vcpm/hostdeps.hpp"
#include "vcpm/plugins.hpp"
#include "vcpm/prebuilt.hpp"
#include "vcpm/sbom.hpp"
#include "vcpm/sha256.hpp"
#include "vcpm/toolchains.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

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

namespace fs = std::filesystem;

namespace {

// V10-R1: the version stamp — the single source of truth every build path
// (Makefile bootstrap AND self-hosted vcpm.json) compiles from. Semver,
// because npm's first command after install is `--version`, and a
// distributed binary that cannot say WHO IT IS is a mystery.
static constexpr const char* k_version = "0.15.59";

void usage(std::FILE* out) {
    std::fputs(
        "usage: vcpm [--help] [--version] <command> [args]\n"
        "\n"
        "commands:\n"
        "  validate <vcpm.json>  parse + schema-check a manifest;\n"
        "                        exits nonzero on any diagnostic\n"
        "  install [vcpm.json]   fetch + build deps into .dependencies/ via\n"
        "                        vcpkg; project-local binary cache; runs the\n"
        "                        host-prerequisite preflight (--no-preflight\n"
        "                        to skip). With --prefix <dir>: build, then\n"
        "                        stage the manifest's install block into\n"
        "                        <dir> (bin/, lib/, include/, share/) with a\n"
        "                        SHA-256 receipt; --dry-run announces only\n"
        "  uninstall [vcpm.json] remove what the receipt at\n"
        "                        <prefix>/share/<name>/.vcpm-receipt.json\n"
        "                        proves is ours (hash-verified; tampered\n"
        "                        files kept). Prefix: --prefix <dir> or\n"
        "                        VCPM_PREFIX\n"
        "  doctor [vcpm.json]    report the host prerequisites the dep graph\n"
        "                        demands; exits nonzero when one is missing\n"
        "  config [--check|--non-interactive] [vcpm.json]\n"
        "                        resolve the \"config\" block into .vcpmrc:\n"
        "                        prompts on a TTY (validating path existence\n"
        "                        before saving), NEVER blocks in CI; --check /\n"
        "                        --non-interactive preflight non-interactively\n"
        "  build [vcpm.json]     generate .build/build.ninja and run ninja\n"
        "  test [vcpm.json]      build, then run the \"test\" script\n"
        "                        (logs through tail -n 40); a non-file\n"
        "                        argument filters test binaries by stem\n"
        "  run [vcpm.json|name] build, then run the \"start\" script —\n"
        "                        or any declared script (vcpm run <name>)\n"
        "  compdb [vcpm.json]   generate .build/compile_commands.json — the\n"
        "                        LSP contract (clangd/VS Code/Neovim); --link\n"
        "                        also places a root-relative symlink\n"
        "  export <ide> --out <dir> [vcpm.json]\n"
        "                        lower the resolved graph into the canonical\n"
        "                        deterministic JSON IR (export-ir.json) and\n"
        "                        render the IDE template bundle; ide: vs2022\n"
        "                        | xcode; the bundle resolves via --template-\n"
        "                        dir <path>, then $VCPM_TEMPLATE_PATH/<ide>,\n"
        "                        then ~/.local/share/vcpm/templates/<ide>\n"
        "  sbom [--format cyclonedx|spdx] [--out <file>] [--check-licenses]\n"
        "                        [--full-closure] [vcpm.json]\n"
        "                        emit a deterministic SBOM of the resolved\n"
        "                        graph: every dep's license rides only when a\n"
        "                        source states it (the honor law); default\n"
        "                        format cyclonedx, default output stdout.\n"
        "                        --check-licenses instead runs the licensePolicy\n"
        "                        copyleft gate: a denied/unknown license dies\n"
        "                        nonzero with the provenance chain\n"
        "                        --full-closure widens the emission to the full\n"
        "                        transitive graph (the bean-counters' ask)\n"
        "  add <name>[@<spec>] [--git <url> [--tag <t>|--rev <r>]]\n"
        "                        [--path <dir> | --registry <reg> --package\n"
        "                        <pkg>] [--scope <name>|--dev] [vcpm.json]\n"
        "                        declare a dependency in vcpm.json: the\n"
        "                        licensePolicy pre-check runs BEFORE any byte\n"
        "                        lands (a denied dep dies with zero disk\n"
        "                        mutation); the rewrite preserves the\n"
        "                        manifest's formatting and key order\n"
        "  remove <name> [vcpm.json]\n"
        "                        excise a declared dep from vcpm.json — the\n"
        "                        member's comma and dangling whitespace ride\n"
        "                        out, every other byte preserved; the result\n"
        "                        re-validates before the write\n"
        "  init [--app|--lib]   scaffold vcpm.json + src/main.cpp +\n"
        "                        tests/test_smoke.cpp + .clangd in the\n"
        "                        current directory (refuses to overwrite)\n"
        "  package [--format tar.zst|zip] [--prefix <dir>] [vcpm.json]\n"
        "                        bundle the staged install tree (verified\n"
        "                        against .vcpm-receipt.json) into a release\n"
        "                        archive; --prefix or VCPM_PREFIX names it\n"
        "\n"
        "the target axis (install/build/test/run/compdb):\n"
        "  --target <triple|path>  the platform identity for \"when\" blocks;\n"
        "                        a builtin triple (x86_64-w64-mingw32,\n"
        "                        aarch64-linux-gnu, wasm32-emscripten,\n"
        "                        aarch64-apple-darwin) or a path to a\n"
        "                        closed-schema toolchain JSON. Env: VCPM_TARGET\n"
        "                        (the flag beats the env; last flag wins).\n"
        "                        Cross builds land under .build/<triple>/;\n"
        "                        install maps the profile's vcpkg_triplet to\n"
        "                        vcpkg's --triplet (\"none\" bypasses vcpkg);\n"
        "                        vcpm test routes matched binaries through the\n"
        "                        profile's \"emulator\" (cross + none = [SKIPPED])\n",
        out);
}

// --- validation -----------------------------------------------------------

int print_diagnostics(const std::string& origin,
                      const std::vector<vcpm::json::error>& errors) {
    for (const auto& e : errors) {
        std::fprintf(stderr, "%s:%zu:%zu: error: %s\n", origin.c_str(), e.line,
                     e.col, e.message.c_str());
    }
    return 1;
}

int cmd_validate(int argc, char** argv) {
    if (argc < 1) {
        std::fputs("vcpm validate: missing manifest path\n", stderr);
        usage(stderr);
        return 1;
    }
    const std::string path = argv[0];
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n", path.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), path);
    if (vr.ok) return 0;
    return print_diagnostics(path, vr.errors);
}

// --- config verb: V24-R5 ---------------------------------------------------

// The REAL accessors the CLI injects into the loader — getenv for env,
// stdin for the prompt. The loader itself never touches either (the
// injection law: tests fake everything, the CLI wires the real world).
std::string env_get(const std::string& name) {
    const char* v = std::getenv(name.c_str());
    return v ? std::string(v) : std::string();
}

std::string stdin_prompt(const vcpm::manifest::config_entry& entry) {
    std::printf("%s: ", entry.prompt.c_str());
    std::fflush(stdout);
    char buf[4096];
    if (!std::fgets(buf, sizeof buf, stdin)) return ""; // EOF = decline
    std::string line = buf;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' ||
                             line.back() == ' ' || line.back() == '\t'))
        line.pop_back();
    return line;
}

int cmd_config(int argc, char** argv) {
    std::string manifest;
    bool check = false;
    bool non_interactive = false;
    for (int i = 0; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--check") {
            check = true;
        } else if (a == "--non-interactive") {
            non_interactive = true;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        } else {
            std::fprintf(stderr, "vcpm: error: unknown argument '%s'\n",
                         std::string(a).c_str());
            usage(stderr);
            return 1;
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

    if (vr.manifest.config.empty()) {
        std::fputs("vcpm config: no config block declared — nothing to "
                   "resolve\n",
                   stdout);
        return 0;
    }

    // root = the manifest's directory; .vcpmrc lives beside it.
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const std::string rc_path = (fs::path(root_s) / ".vcpmrc").string();

    // --check and --non-interactive both force the never-block path: the
    // gate (resolve_interactive) never prompts under either — CI safety.
    const bool no_prompt = check || non_interactive;
    const bool tty = ::isatty(::fileno(stdin)) != 0;

    const auto r = vcpm::config::resolve_interactive(
            vr.manifest.config, rc_path, env_get, stdin_prompt, tty,
            no_prompt);
    if (!r.ok) {
        // The loader's diagnostics are self-contained (they name the key,
        // the env var, and .vcpmrc) — printed verbatim, never double-
        // prefixed.
        for (const auto& e : r.errors)
            std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());
        return 1;
    }
    // The preflight report: every resolved key with its provenance.
    for (const auto& v : r.values)
        std::printf("vcpm config: %s = %s (from %s)\n", v.key.c_str(),
                    v.value.c_str(), v.source.c_str());
    return 0;
}

// --- toolchain probe: measured, not assumed ---------------------------------

bool have_command(const std::string& name) {
    std::string cmd = "command -v " + name + " >/dev/null 2>&1";
    int rc = std::system(cmd.c_str());
    return rc == 0;
}

// Capture a command's combined output + exit code. Preflight is the one place the
// CLI must READ a subprocess's output rather than just inherit it: the dry-run
// plan on stdout is data (the resolved graph), not terminal noise. stderr is
// folded in (2>&1); parse_plan ignores prose, so warnings cannot poison it.
struct captured_run {
    int code;
    std::string out;
};

captured_run capture(const std::string& cmd) {
    std::string full = cmd + " 2>&1";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return {-1, "<popen failed>"};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int status = pclose(p);
    const int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status)
                                                        : -1;
    return {code, out};
}

// Forward declarations: the V3/V5 spec helpers live further down the file but are
// used by the generated-manifest writer below.
bool is_vcpkg_package_name(const std::string& s);
std::string normalize_spec(const std::string& spec);
std::string probe_registry_baseline();

// --- V13-R3: the version database — "vcpm resolves ranges itself" ------------
//
// npm-style ranges have NO wire equivalent in vcpkg 2026-11-30 (probed
// 2026-12-14: the `name@spec` string form is rejected outright as "not a
// valid package name"; every version constraint — overrides included —
// demands a builtin-baseline). The Commander's ruling (2026-12-14): vcpm
// resolves ranges itself. The resolver reads the registry's OWN version
// database — $VCPKG_ROOT/versions/<first-char>-/<name>.json, shape
// {"versions": [{"git-tree": ..., "version": ..., "port-version": ...},
// ...]} (newest-first) — and pins the best EXACT match via overrides +
// builtin-baseline. Matching is on VERSION only: the highest satisfying
// version wins; port-version breaks ties deterministically. The pin renders
// in vcpkg's own version syntax: "version", or "version#port-version"
// when the port-version is non-zero.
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

// Author the generated .dependencies/vcpkg.json — the ONE file vcpm writes for
// vcpkg. Shared by install and doctor so the dry-run oracle sees one channel,
// never two that can drift. A dep name that can never be a vcpkg package
// (underscore, uppercase, punctuation — diesel's gtest_main) is filtered from the
// install channel and rides the pkg-config channel only; features ride vcpkg's
// own object form; libs-form deps enter as bare names.
//
// V13-R3 WIRE LAW — every string dep rides BARE. The `name@spec` form is
// dead (probed 2026-12-14: vcpkg 2026-11-30 rejects it outright as "not a
// valid package name"). An EXPLICIT spec resolves against the registry's
// version DB and pins via `overrides` + `builtin-baseline` — the only wire
// format real vcpkg accepts (probed 2026-12-14: every version constraint,
// overrides included, demands a builtin-baseline); the baseline is a runtime
// probe of the registry's HEAD (VCPKG_ROOT), never hardcoded. THREE-STATE
// PROBE LAW: unprobeable registry -> honest degradation (bare names + a
// note, never a failure); probeable but unsatisfiable -> death, naming the
// spec. A PERMISSIVE spec stays pinned by the lock when one exists
// (V10-R2, unchanged): the manifest is intent, the lock is history.
bool write_generated_vcpkg_manifest(
    const vcpm::manifest::model& m, const fs::path& deps_dir,
    const std::map<std::string, std::string>& lock_deps) {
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
            // V13-R3: an explicit spec resolves against the version DB —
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
            // V10-R2 (unchanged): a permissive spec stays pinned by the
            // lock when one exists and the baseline is probeable.
            const auto locked = lock_deps.find(kv.first);
            if (locked != lock_deps.end()) {
                ++unpinned_locked;
                if (!baseline.empty()) {
                    nlohmann::json ov;
                    ov["name"] = kv.first;
                    ov["version"] = locked->second;
                    overrides.push_back(std::move(ov));
                }
            }
        }
        dep_arr.push_back(kv.first); // V13-R3 wire law: BARE, always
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

// Reads + validates the project's vcpm.lock, when one exists. Install and
// doctor read it through THIS one channel — no drift between the two. A
// missing lock is not an error (it is born on the first successful install);
// a corrupt or wrong-shape one is diagnosed positionally and fails the
// command BEFORE vcpkg runs. Returns the full lock model (both channels:
// vcpkg version pins + git pins) via `out`; false means "diagnostics
// printed, exit nonzero".
bool read_lockfile(const fs::path& root, vcpm::lockfile::model& out) {
    std::error_code ec;
    const fs::path lock_path = root / "vcpm.lock";
    std::error_code exists_ec;
    if (!fs::exists(lock_path, exists_ec)) return true;
    std::ifstream in(lock_path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open lockfile\n",
                     lock_path.string().c_str());
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto lr = vcpm::lockfile::parse(ss.str());
    if (!lr.ok) {
        print_diagnostics(lock_path.string(), lr.errors);
        return false;
    }
    out = lr.value;
    return true;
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
        if (!m.suggestion.empty())
            std::fprintf(stderr, "  (install: %s)", m.suggestion.c_str());
        std::fputs("\n", stderr);
    }
    if (report.pm == vcpm::hostdeps::PkgManager::Unknown)
        std::fputs("vcpm: note: no known package manager detected; install the "
                   "missing prerequisites for your distro\n",
                   stderr);
    return true;
}

// R5: the probe cache wraps both preflight paths identically — load (seed only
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

vcpm::ninja::toolchain probe_toolchain(bool& found) {
    found = false;
    // gcc family first, then clang. MSVC arrives with its own probe (V3+).
    // V22: the C channel rides cc alongside — if the box has g++ but no gcc
    // (pathological), cc stays empty and rule cc borrows cxx; the probe
    // stays honest, the fallback is documented, never a hope.
    if (have_command("g++")) {
        found = true;
        return {"gcc", have_command("gcc") ? "gcc" : "", "g++", "ar"};
    }
    if (have_command("clang++")) {
        found = true;
        return {"clang", have_command("clang") ? "clang" : "", "clang++",
                "ar"};
    }
    return {};
}

// --- V3 helpers: capture, trim, spec normalization ---------------------------

std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Runs a shell command, capturing combined output; returns the exit code.
int capture_cmd(const std::string& cmd, std::string& out) {
    FILE* p = popen((cmd + " 2>&1").c_str(), "r");
    if (!p) return -1;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    return (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : 1;
}

// --- V14: the platform axis -------------------------------------------------
//
// A "when" block's predicates evaluate against the TARGET platform. The
// native build's target IS the host, and the host's identity comes from the
// platform's OWN words — uname for os/arch, the compiler's -dumpmachine for
// the triple. Provenance over folklore: nothing is hardcoded about WHERE
// vcpm runs. An unprobeable identity is "" — which matches NO predicate list
// (honest non-match, never a fabricated one).

struct platform_id {
    std::string os;     // "linux" (uname -s, lowered); "" = unprobeable
    std::string arch;   // "x86_64" (uname -m); "" = unprobeable
    std::string triple; // "x86_64-pc-linux-gnu" (<cxx> -dumpmachine); "" = none
};

static std::string lower_ascii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static platform_id probe_platform(const vcpm::ninja::toolchain& tc) {
    platform_id p;
    std::string out;
    if (capture_cmd("uname -s", out) == 0) p.os = lower_ascii(trim(out));
    out.clear();
    if (capture_cmd("uname -m", out) == 0) p.arch = trim(out);
    out.clear();
    if (!tc.cxx.empty() && capture_cmd("'" + tc.cxx + "' -dumpmachine", out) == 0)
        p.triple = trim(out);
    return p;
}

// V19-R2: THE NASM FORMAT INFERENCE — the triple's OWN words (the
// platform-identity law): x86_64/amd64 -> win64 (windows), macho64 (apple),
// elf64 (everything else — linux/posix); i386..i686 -> win32 (windows),
// elf32 (everything else). Non-x86: "" — nasm is x86-only; the honest gap
// (a per-target "nasmFormat" override can still rescue a flat binary).
std::string infer_nasm_format(const std::string& triple) {
    const bool win = triple.find("mingw") != std::string::npos ||
                     triple.find("windows") != std::string::npos;
    const bool apple = triple.find("darwin") != std::string::npos ||
                       triple.find("apple") != std::string::npos;
    if (triple.rfind("x86_64", 0) == 0 || triple.rfind("amd64", 0) == 0)
        return win ? "win64" : (apple ? "macho64" : "elf64");
    if (triple.rfind("i386", 0) == 0 || triple.rfind("i486", 0) == 0 ||
        triple.rfind("i586", 0) == 0 || triple.rfind("i686", 0) == 0)
        return win ? "win32" : "elf32";
    return "";
}

// Fold every matching "when" block into its target, at the MODEL level:
// src, defines and DEPS merge. A block matches when EVERY predicate list
// the block CARRIES contains the platform's value (AND across predicate
// kinds, OR within a list); a list the block does not carry does not
// filter; a block with no predicates matches unconditionally.
//
// V14-R6: the deps merge channel. A matching block's deps fold into the
// project-GLOBAL dep map, FIRST-WINS (merge_path_deps's law: one package,
// one constraint) — the manifest's own top-level declaration stands, and a
// block can only ADD names the project has not already constrained.
//
// V14-R7: the systemLibs merge channel. A matching block's systemLibs fold
// into the TARGET's own link layer — append, declaration order within the
// channel (the defines precedent). A static archive has no link step:
// structural exclusion, same as custom targets vs defines.
void merge_when_blocks(vcpm::manifest::model& m, const platform_id& plat) {
    for (auto& tgt : m.targets) {
        for (const auto& wb : tgt.when) {
            bool match = true;
            if (!wb.os.empty())
                match = match &&
                        std::find(wb.os.begin(), wb.os.end(), plat.os) !=
                            wb.os.end();
            if (!wb.arch.empty())
                match = match &&
                        std::find(wb.arch.begin(), wb.arch.end(), plat.arch) !=
                            wb.arch.end();
            if (!wb.triple.empty())
                match = match &&
                        std::find(wb.triple.begin(), wb.triple.end(),
                                  plat.triple) != wb.triple.end();
            if (!match) continue;
            tgt.src.insert(tgt.src.end(), wb.src.begin(), wb.src.end());
            tgt.defines.insert(tgt.defines.end(), wb.defines.begin(),
                               wb.defines.end());
            // V14-R7: the systemLibs merge channel — the TARGET's own link
            // layer, append (the defines precedent: declaration order within
            // the channel; a static archive's link step does not exist —
            // structural exclusion, not policed).
            tgt.system_libs.insert(tgt.system_libs.end(),
                                   wb.system_libs.begin(),
                                   wb.system_libs.end());
            // V19-R1: the asm merge channel — the TARGET's own asm flags,
            // append (the defines precedent: declaration order within the
            // channel; the emitter rides them on the asm edges).
            tgt.asm_flags.insert(tgt.asm_flags.end(), wb.asm_flags.begin(),
                                 wb.asm_flags.end());
            // V22-R6: the exports merge channel — the TARGET's own ABI
            // allowlist, append (the defines precedent; the emitter sorts +
            // dedups, so declaration order within the channel is the wire's
            // truth, never the verdict).
            tgt.exports.insert(tgt.exports.end(), wb.exports.begin(),
                               wb.exports.end());
            // V14-R6: the deps merge channel — project-GLOBAL, FIRST-WINS
            // (merge_path_deps's law): a top-level declaration stands; the
            // block only ADDS names the project has not constrained.
            for (const auto& kv : wb.deps) {
                const vcpm::manifest::dep_spec spec =
                    vcpm::manifest::dep_spec_from_wire_string(kv.second);
                if (!m.deps.count(kv.first))
                    m.deps[kv.first] = spec;
                // V15-R4: the association law extends to the when-fold: a
                // block's sdk-kind dep is recorded on the OWNING target (the
                // fold adds to the GLOBAL map first-wins; the association is
                // the per-target fact that survives it). V25-R4: the
                // prebuilt kind rides the same lane.
                if ((m.deps[kv.first].source_kind == "sdk" ||
                     m.deps[kv.first].source_kind == "prebuilt") &&
                    std::find(tgt.sdk_dep_names.begin(),
                              tgt.sdk_dep_names.end(), kv.first) ==
                        tgt.sdk_dep_names.end())
                    tgt.sdk_dep_names.push_back(kv.first);
            }
        }
    }
}

// --- V14-R2: the target axis ------------------------------------------------
//
// --target <triple|path> / --target=<...> / VCPM_TARGET resolve ONE closed
// toolchain profile (toolchains.hpp), which then IS the platform identity
// for "when" predicates. Flag beats env; the LAST flag wins. Resolution
// dies BEFORE anything is generated or written — a bad axis never produces
// an artifact (the V13-R3 resolve-or-die law, extended to the toolchain).

enum class target_flag_state { absent, found, malformed };

// Pull --target / --target=VALUE out of an argv slice (mutates: removes the
// flag and its value; the LAST occurrence wins — npm's own habit). A
// valueless flag is malformed: diagnosed here, fatal everywhere.
static target_flag_state take_target_flag(std::vector<std::string>& args,
                                          std::string& spec) {
    target_flag_state state = target_flag_state::absent;
    const std::string prefix = "--target=";
    for (size_t i = 0; i < args.size();) {
        if (args[i] == "--target") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr,
                             "vcpm: error: --target requires a value (a "
                             "builtin triple or a path to a toolchain "
                             "JSON)\n");
                return target_flag_state::malformed;
            }
            spec = args[i + 1];
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i),
                       args.begin() + static_cast<std::ptrdiff_t>(i) + 2);
            state = target_flag_state::found; // no ++i: the shifted element
                                              // slides into slot i — scan it
        } else if (args[i].rfind(prefix, 0) == 0) {
            spec = args[i].substr(prefix.size());
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i));
            state = target_flag_state::found;
        } else {
            ++i;
        }
    }
    return state;
}

static bool g_target_axis = false;
static vcpm::toolchains::profile g_target;
// V16-R1: the distro-mode switch (--system-deps): host pkg-config channel,
// vcpkg's world bypassed entirely. Stripped in main before verb dispatch —
// ONE law, every entry that generates a build graph.
static bool g_system_deps = false;
// V16-R2: the packager-environment switch (--respect-env, or its ambient
// twin VCPM_DISTRO_MODE=1). The switch is the flag's — an un-opted-in
// CXXFLAGS is folklore, pinned BOTH ways by the suite.
static bool g_respect_env = false;
// V16-R4: the offline lane (--offline + --vendor-dir): git/registry deps
// resolve from the packager's pre-fetched dirs — no git, no network, no
// clones. The vendor dir means nothing online: a silent ignore is a lie.
static bool g_offline = false;
static std::string g_vendor_dir;
// V17-R1: the sanitizer list (--sanitize=asan,ubsan): the closed set is the
// spec's own words (asan|ubsan|tsan), validated at strip time — fail fast,
// never a mystery flag at link time. Rides compile AND link edges: the
// runtime ships with the link.
static std::string g_sanitize;
// V17-R6: the per-invocation build flags (the Commander's ruling: flags,
// not manifest members — zero footprint, per-run semantics). --lto and
// --coverage ride compile AND link edges like --sanitize (-flto / --coverage
// are pairs: the IR compiles in / the .gcno instruments, the link resolves
// it / the gcov runtime records). --lint runs clang-tidy (probe-gated) as a
// post-build pass — a SEPARATE analysis, not an edge flag.
static bool g_lto = false;
static bool g_coverage = false;
static bool g_lint = false;

// V16-R2: THE PACKAGER ENVIRONMENT LAW. The distro's words are honored ONLY
// when opted in: CC/CXX/AR override the tool names; CXXFLAGS/LDFLAGS are
// APPENDED AFTER the semantic flags — the V14-R3 order law: distro
// hardening overrides win cleanly, never fight them. Whitespace-split, no
// shell quoting games: packagers pass flag lists, not command lines.
// V22: CC rides the C channel (the .c edges), exactly as CXX rides cxx.
static void apply_distro_env(vcpm::ninja::toolchain& tc) {
    if (!g_respect_env) return;
    if (const char* cc = std::getenv("CC"); cc != nullptr && *cc != '\0')
        tc.cc = cc;
    if (const char* cxx = std::getenv("CXX"); cxx != nullptr && *cxx != '\0')
        tc.cxx = cxx;
    if (const char* ar = std::getenv("AR"); ar != nullptr && *ar != '\0')
        tc.ar = ar;
    const auto append_env = [](const char* name,
                               std::vector<std::string>& into) {
        const char* v = std::getenv(name);
        if (v == nullptr) return;
        const std::string s(v);
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() &&
                   std::isspace(static_cast<unsigned char>(s[i])))
                ++i;
            const size_t b = i;
            while (i < s.size() &&
                   !std::isspace(static_cast<unsigned char>(s[i])))
                ++i;
            if (i > b) into.push_back(s.substr(b, i - b));
        }
    };
    append_env("CXXFLAGS", tc.cflags);
    append_env("LDFLAGS", tc.ldflags);
}
// V14-R3: the WHOLE build tree's home — ".build" natively, ".build/<triple>"
// under the target axis. One concept, every consumer: run_ninja, the DB
// birth, the build.ninja write, the plugin payload, V12 staging, compdb
// --link. The emitter takes it as a parameter; main.cpp owns the law.
static std::string g_build_prefix = ".build";

// Resolve the axis: flag beats env; no flag and no env = the native build
// (R1 behavior, unchanged). On success the profile is live in the globals;
// on failure a diagnostic is already on stderr and the caller returns 1.
static bool resolve_target_axis(std::vector<std::string>& args) {
    std::string spec;
    const auto state = take_target_flag(args, spec);
    if (state == target_flag_state::malformed) return false;
    if (state == target_flag_state::absent) {
        const char* env = std::getenv("VCPM_TARGET");
        if (env == nullptr || *env == '\0') return true; // native: unchanged
        spec = env;
    }

    vcpm::toolchains::profile prof;
    if (spec.find('/') != std::string::npos ||
        (!spec.empty() && spec.front() == '.')) {
        // PATH form — the plugin path_form law (an entry carrying '/' or
        // starting with '.' is a path): the file must EXIST or the axis
        // dies naming it.
        std::error_code ec;
        if (!fs::is_regular_file(spec, ec)) {
            std::fprintf(stderr, "vcpm: error: toolchain file not found: %s\n",
                         spec.c_str());
            return false;
        }
        std::ifstream in(spec, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        const auto pr = vcpm::toolchains::parse_profile_text(text, spec);
        if (!pr.ok) {
            print_diagnostics(spec, pr.errors);
            return false;
        }
        prof = pr.prof;
    } else if (!vcpm::toolchains::lookup_builtin(spec, prof)) {
        std::string names;
        for (const auto& n : vcpm::toolchains::builtin_triple_names()) {
            if (!names.empty()) names += ", ";
            names += n;
        }
        std::fprintf(stderr,
                     "vcpm: error: unknown --target \"%s\" (builtin triples:"
                     " %s; or a path to a toolchain JSON)\n",
                     spec.c_str(), names.c_str());
        return false;
    }

    // A name is a promise, PATH is the judge: every declared compiler must
    // exist on PATH, or the axis dies naming the missing command. cxx is
    // probed first — vcpm is a C++ builder; cc and ar follow.
    for (const std::string* cmd : {&prof.cxx, &prof.cc, &prof.ar}) {
        if (cmd->empty()) continue;
        std::string out;
        if (capture_cmd("command -v '" + *cmd + "'", out) != 0) {
            std::fprintf(stderr,
                         "vcpm: error: --target \"%s\": compiler not found "
                         "on PATH: %s (install it, or point --target at a "
                         "toolchain JSON whose compilers exist)\n",
                         spec.c_str(), cmd->c_str());
            return false;
        }
    }

    g_target_axis = true;
    g_target = std::move(prof);
    // V14-R3: the axis relocates the tree — native and cross incremental
    // caches then live in sibling directories and can never clobber. (The
    // triple shape is parse-validated: single path component, no escapes.)
    g_build_prefix = ".build/" + g_target.triple;
    return true;
}

// With the target axis live, the platform identity IS the profile's:
// declared os/arch win, the probe fills the gaps, and the profile triple
// ALWAYS wins (it names the build layout, so it names the predicate axis
// too). Native (no axis): probe_platform — the host's own words, R1's law.
static platform_id target_platform_identity(const vcpm::ninja::toolchain& tc) {
    platform_id p = probe_platform(tc);
    if (!g_target.os.empty()) p.os = g_target.os;
    if (!g_target.arch.empty()) p.arch = g_target.arch;
    p.triple = g_target.triple;
    return p;
}

// V14-R6: the platform identity when-block predicates ride, from wherever
// the merge happens — install's wire AND the build's graph. Both commands
// must name the SAME deps, so both ride this one function. Axis live: the
// profile IS the identity (R2's law). Native: the host's own words (R1).
// Best-effort compiler probe: no compiler on PATH leaves triple "" — triple
// predicates fail closed (R1's law); os/arch still probe from uname. An
// unprobeable identity matches NO predicate list: honest non-match, never
// a fabricated one.
static platform_id current_platform_identity() {
    bool found = false;
    const auto tc = probe_toolchain(found);
    (void)found; // deliberately unread: best-effort, not a hard death
    return g_target_axis ? target_platform_identity(tc) : probe_platform(tc);
}

// V11: captures STDOUT only; stderr passes through to the terminal (honesty
// by passthrough). Used to query ninja's compdb — merging stderr into the
// JSON pipe would corrupt the payload. The exit code is deliberately not
// consulted: content validation (vcpm::compdb::render) is the authority.
std::string capture_stdout(const std::string& cmd) {
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "<popen failed>";
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

// Version-spec normalization (semantics in, flags out): empty/`*` → bare
// name; operator-prefixed → through verbatim; bare version → `=version`.
std::string normalize_spec(const std::string& spec) {
    if (spec.empty() || spec == "*") return "";
    const char c = spec[0];
    if (c == '=' || c == '<' || c == '>' || c == '^' || c == '~') return spec;
    return "=" + spec;
}

// V10-R2 — the baseline probe. vcpkg's manifest mode rejects EVERY version
// constraint — `version>=` keys AND `overrides` alike — without a
// builtin-baseline (probed 2026-12-14 on vcpkg 2026-11-30). The honest
// source of a baseline is the registry's OWN head: `git -C "$VCPKG_ROOT"
// rev-parse HEAD` — a runtime probe, never a hardcoded sha (the
// nothing-hardcoded law). TOTAL: unset, empty, or unprobeable registry -> ""
// (empty string), and pinning degrades to permissive resolution with an
// honest note. No throws, no luck.
std::string probe_registry_baseline() {
    const char* root = std::getenv("VCPKG_ROOT");
    if (root == nullptr || *root == '\0') return "";
    std::string out;
    if (capture_cmd("git -C '" + std::string(root) + "' rev-parse HEAD",
                    out) != 0)
        return "";
    return trim(out);
}

// vcpkg's package-name law, mirrored from the tool's own rejection (probed
// 2026-12-11 on diesel: vcpkg rejects "gtest_main" with "must be lowercase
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

// Scans a directory for triplet subdirectories; returns sorted names.
// A triplet is a PREFIX: it holds include/ or lib/ (the vcpkg layout protocol).
// vcpkg 2026-11-30 also drops a metadata dir beside the triplet dirs
// (vcpkg_installed/vcpkg/{status,manifest-info.json,...}) — probed 2026-12-11
// on diesel. The structural rule is name-independent: whatever future vcpkg
// metadata appears, only prefixes count as triplets.
std::vector<std::string> scan_triplets(const std::string& dir_s) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::is_directory(dir_s, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir_s, ec)) {
        if (!fs::is_directory(e.path(), ec)) continue;
        const fs::path p = e.path();
        if (fs::is_directory(p / "include", ec) ||
            fs::is_directory(p / "lib", ec))
            out.push_back(p.filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// V3 law: link flags come from pkg-config, not filename archaeology. Every
// top-level dep with a string spec is queried (--cflags, --libs) with
// PKG_CONFIG_PATH pointed at .dependencies/installed/<triplet>/lib/pkgconfig.
// That yields exact transitive link order, system libs, and -D defines for
// free — the 80% trap (dumping include/lib dirs blind) dies here.
// V5 exception, declared in the manifest, never guessed: a dep whose value is
// { "libs": [...] } ships no .pc anywhere (yoga's shape). The resolver
// synthesizes -I<include>/-L<lib>/-l<name> from the vcpkg layout PROTOCOL —
// documented triplet layout, declaration order preserved (link order is
// semantic) — and never consults pkg-config for it.
bool resolve_external_deps(
    const std::string& origin, const std::string& root_s,
    const std::map<std::string, vcpm::manifest::dep_spec>& deps,
    std::map<std::string, vcpm::ninja::external_dep_flags>& out) {
    // The pkg-config requirement is lazy: a libs-form-only project never
    // needs it (channel independence, pinned by the poison spy in V5 tests).
    const bool need_pkg_config = std::any_of(
        deps.begin(), deps.end(),
        [](const auto& kv) { return kv.second.libs.empty(); });
    if (need_pkg_config && !have_command("pkg-config")) {
        std::fputs("vcpm: error: pkg-config not found on PATH\n", stderr);
        return false;
    }
    // V16-R1: THE SYSTEM-DEPS LANE — the distro's own channel: no triplet
    // scan, no .dependencies/ demand, no PKG_CONFIG_PATH override. The
    // PKG_CONFIG env var (the packager cross-sysroot law) names the binary;
    // its absence falls back to PATH's pkg-config. Every string-spec dep
    // resolves against host pkg-config or dies naming the dep (fail fast —
    // the spec's clear missing-library diagnostic). The libs-form is the
    // vcpkg channel's (triplet-layout synthesis): under --system-deps it
    // dies naming the member — a silent ignore is a lie.
    if (g_system_deps) {
        const char* pc_env = std::getenv("PKG_CONFIG");
        const std::string pc =
            (pc_env && *pc_env != '\0') ? pc_env : "pkg-config";
        if (need_pkg_config && !have_command(pc)) {
            std::fprintf(stderr,
                         "vcpm: error: %s not found (PKG_CONFIG / PATH)\n",
                         pc.c_str());
            return false;
        }
        for (const auto& kv : deps) {
            if (!kv.second.libs.empty()) {
                std::fprintf(stderr,
                             "%s: error: dep \"%s\": libs-form requires the"
                             " vcpkg channel (triplet layout); --system-deps"
                             " resolves string specs against host pkg-config"
                             "\n",
                             origin.c_str(), kv.first.c_str());
                return false;
            }
            std::string captured;
            if (capture_cmd(pc + " --cflags '" + kv.first + "'",
                            captured) != 0) {
                std::fprintf(stderr,
                             "%s: error: pkg-config cannot resolve dep"
                             " \"%s\" (system channel): %s\n",
                             origin.c_str(), kv.first.c_str(),
                             trim(captured).c_str());
                return false;
            }
            vcpm::ninja::external_dep_flags flags;
            flags.cflags = trim(captured);
            captured.clear();
            if (capture_cmd(pc + " --libs '" + kv.first + "'",
                            captured) != 0) {
                std::fprintf(stderr,
                             "%s: error: pkg-config cannot resolve dep"
                             " \"%s\" (system channel): %s\n",
                             origin.c_str(), kv.first.c_str(),
                             trim(captured).c_str());
                return false;
            }
            flags.libs = trim(captured);
            out[kv.first] = std::move(flags);
        }
        return true;
    }
    const std::string installed_s =
        (fs::path(root_s) / ".dependencies" / "installed").string();
    const std::vector<std::string> triplets = scan_triplets(installed_s);
    if (triplets.empty()) {
        std::fprintf(stderr,
                     "%s: error: manifest declares deps but nothing is "
                     "installed; run `vcpm install` first\n",
                     origin.c_str());
        return false;
    }
    if (triplets.size() > 1) {
        std::fprintf(stderr,
                     "%s: error: found %zu triplets under "
                     ".dependencies/installed/; expected exactly one\n",
                     origin.c_str(), triplets.size());
        return false;
    }
    const std::string pc_path =
        (fs::path(installed_s) / triplets[0] / "lib" / "pkgconfig").string();
    const std::string base = "PKG_CONFIG_PATH='" + pc_path + "' pkg-config ";
    for (const auto& kv : deps) {
        vcpm::ninja::external_dep_flags flags;
        if (!kv.second.libs.empty()) {
            // V5 no-pkg-config channel: synthesize from the documented vcpkg
            // triplet layout (include/, lib/), declaration order preserved.
            flags.cflags = "-I" +
                (fs::path(installed_s) / triplets[0] / "include").string();
            flags.libs = "-L" +
                (fs::path(installed_s) / triplets[0] / "lib").string();
            for (const auto& lib : kv.second.libs) flags.libs += " -l" + lib;
            out[kv.first] = std::move(flags);
            continue;
        }
        std::string captured;
        if (capture_cmd(base + "--cflags " + kv.first, captured) != 0) {
            std::fprintf(stderr,
                         "%s: error: pkg-config cannot resolve dep \"%s\": %s\n",
                         origin.c_str(), kv.first.c_str(),
                         trim(captured).c_str());
            return false;
        }
        flags.cflags = trim(captured);
        captured.clear();
        if (capture_cmd(base + "--libs " + kv.first, captured) != 0) {
            std::fprintf(stderr,
                         "%s: error: pkg-config cannot resolve dep \"%s\": %s\n",
                         origin.c_str(), kv.first.c_str(),
                         trim(captured).c_str());
            return false;
        }
        flags.libs = trim(captured);
        out[kv.first] = std::move(flags);
    }
    return true;
}

// --- V15-R3/V15-R4: the vendor SDK locator channel ---------------------------
//
// THE CONSUMPTION LAW (the path-dep law's twin): sdk-kind deps are
// CONSUMED here — erased from the dep map once resolved, so the vcpkg
// channel never sees them (channel independence: an SDK-only project never
// touches pkg-config, never demands .dependencies/). Each locator resolves
// by the drawn law: the env list is probed IN ORDER (the first var set with
// a non-empty value defines the root); <root>/<includeSubpath> rides the
// include path; <root>/<libSubpath> rides the link search path; libsPosix
// becomes -l flags in declaration order (link order is semantic). The host
// OS selects the pair TODAY — the target-axis-aware selection is a future
// failing test's job. V15-R4 (the Commander's ruling): TWO LANES — the
// PER-TARGET lane resolves a target's sdk_dep_names into ITS OWN flags (the
// emitter rides them on this target's edges only); the GLOBAL lane keeps the
// V15-R3 bake for sdk deps bound only at top level (they ride every target
// through ext_deps). One resolver, two lanes, zero new ninja machinery.
bool resolve_sdk_deps(
    vcpm::manifest::model& m,
    std::map<std::string, vcpm::ninja::external_dep_flags>& out,
    const std::string& project_root) {
    // THE OS-SELECTION LAW (V15-R8): the platform's OWN words select the
    // lib pair — current_platform_identity() IS the axis profile when the
    // axis is live, the host's own words otherwise. Windows identity takes
    // libs_windows; every other identity takes libs_posix.
    const platform_id plat = current_platform_identity();

    // V24-R6: the resolved config feeds the sdk lane — a config entry whose
    // env var matches a locator's env list supplies the SDK root (env >
    // .vcpmrc > default; the 3-arg resolve NEVER prompts, NEVER blocks:
    // CI-safe by construction). cfg_by_env maps env var name -> resolved
    // value; the locator's env law consults it BEFORE the raw getenv (a
    // declared var resolves through the config channel; an undeclared one
    // still rides the process env — backward compat, the V15 law unchanged).
    std::map<std::string, std::string> cfg_by_env;
    {
        const auto cfg = vcpm::config::resolve(
                m.config, (fs::path(project_root) / ".vcpmrc").string(),
                env_get);
        std::map<std::string, std::string> by_key;
        for (const auto& v : cfg.values) by_key[v.key] = v.value;
        for (const auto& [key, entry] : m.config) {
            auto it = by_key.find(key);
            if (it != by_key.end() && !it->second.empty())
                cfg_by_env[entry.env] = it->second;
        }
    }
    // One locator → its flags, by the drawn law. Deaths die honestly, never
    // silently (the reference law and the env law, unchanged).
    auto resolve_one = [&](const std::string& name,
                           vcpm::ninja::external_dep_flags& flags) -> bool {
        const auto lit = m.sdks.find(name);
        if (lit == m.sdks.end()) {
            // Parse's reference sweep died here already; reaching this point
            // means a fold bypassed it (the when-block channel) — die
            // honestly, never silently.
            std::fprintf(stderr,
                         "vcpm: error: dep \"%s\": value \"sdk\" references"
                         " SDK \"%s\", which is not declared in \"sdks\"\n",
                         name.c_str(), name.c_str());
            return false;
        }
        const vcpm::manifest::sdk_spec& locator = lit->second;
        // THE ENV LAW (V24-R6 extended): the first var in declaration order
        // that resolves defines the SDK root. The CONFIG channel comes first
        // (a config entry declaring this var supplies its resolved value —
        // env > .vcpmrc > default); the raw process env is the
        // backward-compatible fallback (an undeclared var, or a config that
        // resolved nothing). An empty value is not a root (the V15 law).
        std::string root;
        for (const auto& var : locator.env) {
            auto cit = cfg_by_env.find(var);
            if (cit != cfg_by_env.end() && !cit->second.empty()) {
                root = cit->second;
                break;
            }
            const char* val = std::getenv(var.c_str());
            if (val && *val != '\0') {
                root = val;
                break;
            }
        }
        if (root.empty() && !locator.pkg_config_fallback.empty()) {
            // THE FALLBACK LAW (V15-R7): env unset → the pkg-config channel.
            // The locator's pkgConfigFallback IS the pkg-config package name
            // (the Commander's ruling: a string — explicit provenance). The
            // flags ride the SAME external_dep_flags the root lane fills: one
            // resolver, two channels, zero new ninja machinery.
            const std::string pkg = locator.pkg_config_fallback;
            if (!have_command("pkg-config")) {
                std::fprintf(stderr,
                             "vcpm: error: sdk \"%s\": env vars unset and"
                             " pkg-config not on PATH (fallback name"
                             " \"%s\")\n",
                             name.c_str(), pkg.c_str());
                return false;
            }
            std::string out_cflags, out_libs;
            // capture_cmd APPENDS to out (its contract — the platform probe
            // relies on it); two queries, two strings, or the second one
            // inherits the first's bytes and a newline splits the ninja line.
            if (capture_cmd("pkg-config --cflags '" + pkg + "'",
                            out_cflags) != 0) {
                std::fprintf(stderr,
                             "vcpm: error: sdk \"%s\": pkg-config --cflags"
                             " query failed for \"%s\" (env vars unset;"
                             " fallback name \"%s\")\n",
                             name.c_str(), pkg.c_str(), pkg.c_str());
                return false;
            }
            flags.cflags = trim(out_cflags);
            if (capture_cmd("pkg-config --libs '" + pkg + "'", out_libs) != 0) {
                std::fprintf(stderr,
                             "vcpm: error: sdk \"%s\": pkg-config --libs"
                             " query failed for \"%s\"\n",
                             name.c_str(), pkg.c_str());
                return false;
            }
            flags.libs = trim(out_libs);
            return true;
        }
        if (root.empty()) {
            std::string tried;
            for (const auto& var : locator.env) {
                if (!tried.empty()) tried += ", ";
                tried += var;
            }
            std::fprintf(stderr,
                         "vcpm: error: sdk \"%s\": no SDK root found"
                         " (env vars tried: %s)\n",
                         name.c_str(),
                         tried.empty() ? "<none declared>" : tried.c_str());
            return false;
        }
        if (!locator.include_subpath.empty())
            flags.cflags =
                "-I" + (fs::path(root) / locator.include_subpath).string();
        std::string libs;
        if (!locator.lib_subpath.empty())
            libs = "-L" + (fs::path(root) / locator.lib_subpath).string();
        // THE OS-SELECTION LAW (V15-R8): the pair selection by the
        // platform's own words — windows identity takes the windows pair.
        const std::vector<std::string>& pair =
            (plat.os == "windows") ? locator.libs_windows : locator.libs_posix;
        for (const auto& lib : pair) libs += " -l" + lib;
        // A lib-only locator yields " -lfakesdk" (leading space); normalize —
        // flags ride as clean tokens in every lane.
        if (!libs.empty() && libs[0] == ' ') libs.erase(0, 1);
        if (!libs.empty()) flags.libs = libs;
        return true;
    };
    // V25-R4: THE PREBUILT RESOLVER — the SAME flag shape as the SDK lane's
    // (includeSubpath → -I, libSubpath → -L, libsPosix/libsWindows → -l by
    // the V15-R8 OS-selection law). THE ROOT LAW: envOverride names the env
    // var — a SET non-empty value IS the root (the local-build bypass);
    // unset falls to the extraction root (prebuilt_root_dir — the single
    // source of truth: the install lane and this lane must agree on the
    // path, or the build reads a root nobody wrote).
    auto resolve_prebuilt_one = [&](const std::string& name,
                                    vcpm::ninja::external_dep_flags& flags)
        -> bool {
        const auto dit = m.deps.find(name);
        if (dit == m.deps.end() || dit->second.source_kind != "prebuilt") {
            std::fprintf(stderr,
                         "vcpm: error: dep \"%s\": not a prebuilt dep (the "
                         "vendor lane's prebuilt channel)\n",
                         name.c_str());
            return false;
        }
        const vcpm::manifest::dep_spec& spec = dit->second;
        std::string root;
        if (!spec.prebuilt_env_override.empty()) {
            const char* val =
                std::getenv(spec.prebuilt_env_override.c_str());
            if (val && *val != '\0') root = val;
        }
        if (root.empty())
            root = vcpm::prebuilt::prebuilt_root_dir(
                (fs::path(project_root) / ".dependencies").string(), name,
                spec.prebuilt_version, plat.triple);
        if (!spec.prebuilt_include_subpath.empty())
            flags.cflags =
                "-I" + (fs::path(root) / spec.prebuilt_include_subpath)
                           .string();
        std::string libs;
        if (!spec.prebuilt_lib_subpath.empty())
            libs = "-L" + (fs::path(root) / spec.prebuilt_lib_subpath)
                             .string();
        const std::vector<std::string>& pair =
            (plat.os == "windows") ? spec.prebuilt_libs_windows
                                   : spec.prebuilt_libs_posix;
        for (const auto& lib : pair) libs += " -l" + lib;
        if (!libs.empty() && libs[0] == ' ') libs.erase(0, 1);
        if (!libs.empty()) flags.libs = libs;
        return true;
    };
    // THE DISPATCH: sdk-kind rides the locator law; prebuilt-kind rides the
    // prebuilt resolver. One lane, two channels (the V15-R4 law extended).
    auto resolve_any = [&](const std::string& name,
                           vcpm::ninja::external_dep_flags& flags) -> bool {
        const auto dit = m.deps.find(name);
        if (dit != m.deps.end() && dit->second.source_kind == "prebuilt")
            return resolve_prebuilt_one(name, flags);
        return resolve_one(name, flags);
    };
    bool ok = true;
    // THE PER-TARGET LANE (V15-R4): the target's sdk_dep_names resolve into
    // ITS OWN flags — the emitter rides them on this target's edges only. A
    // target declaring no SDK deps rides none (the selectivity law).
    for (auto& tgt : m.targets) {
        for (const auto& name : tgt.sdk_dep_names) {
            vcpm::ninja::external_dep_flags flags;
            if (!resolve_any(name, flags)) {
                ok = false;
                continue;
            }
            if (!flags.cflags.empty()) {
                if (!tgt.sdk_cppflags.empty()) tgt.sdk_cppflags += " ";
                tgt.sdk_cppflags += flags.cflags;
            }
            if (!flags.libs.empty()) {
                if (!tgt.sdk_libs.empty()) tgt.sdk_libs += " ";
                tgt.sdk_libs += flags.libs;
            }
        }
    }
    // THE CONSUMPTION LAW: per-target-bound sdk deps are erased from the dep
    // map once resolved — the vcpkg channel never sees them.
    for (auto& tgt : m.targets)
        for (const auto& name : tgt.sdk_dep_names) m.deps.erase(name);
    // THE GLOBAL LANE (V15-R3, preserved): sdk deps bound ONLY at top level
    // keep the old bake — they ride every target through ext_deps. V25-R4:
    // the prebuilt kind rides the same bake (top-level-only bindings).
    std::vector<std::string> names;
    for (const auto& kv : m.deps)
        if (kv.second.source_kind == "sdk" ||
            kv.second.source_kind == "prebuilt")
            names.push_back(kv.first);
    for (const auto& name : names) {
        vcpm::ninja::external_dep_flags flags;
        if (!resolve_any(name, flags)) {
            ok = false;
            continue;
        }
        out[name] = std::move(flags);
        m.deps.erase(name);
    }
    return ok;
}

// --- V8-R3: the plugin orchestration, shared by build / doctor / install -----
//
// The block that used to live inline in execute(): resolve the plugins with ≥1
// target binding, invoke one-per-plugin-type-target (target-name sorted —
// determinism is a law), validate every response against the closed wire
// protocol, and collect honest diagnostics. required_tools probing is NOT
// here: that is a BUILD-PATH gate (execute only — R3 scope discipline).
// `ext_deps` feeds the payload's dep-flag context; build passes the resolved
// flags, doctor/install pass an empty map (nothing is resolved pre-install —
// the honest view, not a fabricated one).
struct plugin_orchestration {
    std::vector<vcpm::plugins::plugin_plan> plans; // target-name sorted
    std::vector<std::string> errors;               // collected, never thrown
};

static plugin_orchestration resolve_plugins(
    const vcpm::manifest::model& m, const std::string& root_s,
    const std::map<std::string, vcpm::ninja::external_dep_flags>& ext_deps) {
    plugin_orchestration result;
    std::vector<std::string> bound_names;
    for (const auto& decl : m.plugins) {
        bool bound = false;
        for (const auto& tgt : m.targets)
            if (tgt.type == decl.name) {
                bound = true;
                break;
            }
        if (bound) bound_names.push_back(decl.name);
    }
    std::sort(bound_names.begin(), bound_names.end());
    std::map<std::string, std::string> exe_by_name;
    for (const auto& decl : m.plugins) {
        if (std::find(bound_names.begin(), bound_names.end(), decl.name) ==
            bound_names.end())
            continue; // unbound plugins are never resolved, never invoked
        const auto res = vcpm::plugins::resolve_decl(decl, root_s);
        if (!res.ok) {
            result.errors.push_back(res.error);
            continue;
        }
        exe_by_name[decl.name] = res.path;
    }
    const std::string project_root =
        fs::absolute(fs::path(root_s)).lexically_normal().string();
    const std::string build_dir =
        fs::absolute(fs::path(root_s) / g_build_prefix).lexically_normal()
            .string();
    std::vector<std::string> dep_cflags, dep_libs;
    for (const auto& kv : ext_deps) { // map: sorted by dep name
        if (!kv.second.cflags.empty()) dep_cflags.push_back(kv.second.cflags);
        if (!kv.second.libs.empty()) dep_libs.push_back(kv.second.libs);
    }
    // V24-R7: the resolved config feeds the plugin payload's context.env —
    // the SAME law as the sdk lane (R6): a config entry whose env var is
    // declared rides the payload (env > .vcpmrc > default). The 3-arg
    // resolve NEVER prompts, NEVER blocks: CI-safe by construction. A
    // malformed rc degrades honestly (no overlay — the payload just carries
    // the process env). cfg_by_env is built ONCE, shared by every target.
    std::map<std::string, std::string> cfg_by_env;
    {
        const auto cfg = vcpm::config::resolve(
                m.config, (fs::path(project_root) / ".vcpmrc").string(),
                env_get);
        std::map<std::string, std::string> by_key;
        for (const auto& v : cfg.values) by_key[v.key] = v.value;
        for (const auto& [key, entry] : m.config) {
            auto it = by_key.find(key);
            if (it != by_key.end() && !it->second.empty())
                cfg_by_env[entry.env] = it->second;
        }
    }
    for (const auto& tgt : m.targets) {
        if (vcpm::manifest::detail::is_target_type(tgt.type)) continue;
        const auto exe_it = exe_by_name.find(tgt.type);
        if (exe_it == exe_by_name.end()) continue; // resolution died above
        vcpm::plugins::payload_opts opts;
        opts.project_root = project_root;
        opts.build_dir = build_dir;
        opts.target_name = tgt.name;
        opts.config = &tgt.config;
        opts.optimize_level = m.optimize; // -1 → JSON null
        opts.dep_cflags = dep_cflags;
        opts.dep_libs = dep_libs;
        opts.config_env = cfg_by_env; // V24-R7: resolved config → context.env
        const auto payload = vcpm::plugins::build_payload(opts);
        const auto inv = vcpm::plugins::invoke_plugin(
            exe_it->second, payload.dump(), project_root);
        if (!inv.spawned) {
            result.errors.push_back("target \"" + tgt.name +
                                    "\": plugin \"" + tgt.type +
                                    "\" could not be invoked: " + inv.error);
            continue;
        }
        if (inv.exit_code != 0) {
            std::string msg = "target \"" + tgt.name + "\": plugin \"" +
                              tgt.type + "\" exited with code " +
                              std::to_string(inv.exit_code);
            if (!inv.err.empty()) msg += "\nplugin stderr:\n" + inv.err;
            result.errors.push_back(msg);
            continue;
        }
        nlohmann::json resp;
        try {
            resp = nlohmann::json::parse(inv.out);
        } catch (const std::exception& e) {
            result.errors.push_back("target \"" + tgt.name +
                                    "\": plugin \"" + tgt.type +
                                    "\" produced malformed JSON: " +
                                    e.what());
            continue;
        }
        vcpm::plugins::plugin_plan plan;
        std::vector<std::string> resp_errors;
        if (vcpm::plugins::validate_response(tgt.type, tgt.name, resp, plan,
                                             resp_errors)) {
            result.plans.push_back(std::move(plan));
        } else {
            for (const auto& e : resp_errors) result.errors.push_back(e);
        }
    }
    return result;
}

// The plugin-error exit channel: every diagnostic carries the manifest path.
static void report_plugin_errors(const std::string& manifest_path,
                                 const std::vector<std::string>& errors) {
    for (const auto& e : errors)
        std::fprintf(stderr, "%s: error: %s\n", manifest_path.c_str(),
                     e.c_str());
}

// --- V13-R1: path deps consumed in place ------------------------------------
//
// A deps value {"path": "..."} names a sibling vcpm package. Its LIB targets
// are lowered into the root model as first-class graph targets; its vcpkg-
// channel deps join the root's resolution guard; every app/test target in the
// merged graph rides the path-dep libs AMBIENTLY — injected into their
// declared deps, where the emitter's existing resolution machinery does the
// rest: public includes ride every compiled edge, static archives and shared
// libs (-l + rpath) ride every link edge. The merge happens at the MODEL
// level, before anything consumes the graph: one namespace, one coordinate
// system, one truth.
//
// Laws (each pinned by tests/test_v13_path_deps.cpp):
//   1. ONLY LIB TARGETS LOWER — a dep's apps/tests/custom targets are the
//      dep's business, never the root graph's (proof: the ghost-source
//      dep_app fixture cannot fail the root build).
//   2. PATH REWRITING — the dep's src/include patterns are project-root
//      relative BY LAW; merging rewrites them root-relative ("../dep/src/
//      *.cpp"), so globs, -I flags, and ninja edges speak one coordinate
//      system. Absolute entries pass through.
//   3. ONE NAMESPACE — a target name claimed by two manifests dies, naming
//      both claimants. A path-dep cycle dies, naming the chain.
//   4. HONEST REFUSAL — git/registry source kinds die "not yet resolvable"
//      (V13-R2/R3 answers them). A missing dep manifest dies naming the
//      path. A schema-broken dep dies with the DEP's own file:line:col.
//   5. CHANNEL FLOW — the dep's vcpkg-channel deps join the root's map,
//      first-wins (the root's own pin is the truth). Path-kind entries are
//      CONSUMED (removed) from the root map: the vcpkg channel never sees
//      them (write_generated_vcpkg_manifest would otherwise leak "dep-math"
//      to vcpkg as a port name; resolve_external_deps would demand
//      pkg-config for nothing).

// V21-R1 forward declarations — the merger's nested demands ride the
// ROOT's own resolution laws (definitions below; the merger is defined
// before them, so the names must be in sight here).
std::string rstrip_trailing_slashes(std::string s);
bool clone_git_package(const fs::path& root_dir, const std::string& name,
                       const std::string& url, const std::string& pin,
                       bool pin_is_tag, const vcpm::lockfile::model& lock,
                       const std::string& origin,
                       vcpm::lockfile::git_pin& evidence_out,
                       fs::path& consumed_out,
                       std::vector<std::string>& errors);

namespace {

// Rewrite one root-relative pattern (dep coordinates) into project-root
// coordinates. Absolute entries pass through (law 2). The join is lexical:
// "../dep" / "src/*.cpp" = "../dep/src/*.cpp", no normalization — glob
// expansion and ninja edges keep the honest shape.
std::string rewrite_dep_pattern(const std::string& pattern,
                                const std::string& rel_prefix) {
    if (pattern.empty() || pattern[0] == '/') return pattern;
    if (rel_prefix.empty() || rel_prefix == ".") return pattern;
    return (fs::path(rel_prefix) / pattern).string();
}

// V21-R1: a stack frame — the manifest path (the cycle guard's key) plus
// the package NAME (the provenance chains' vocabulary: "rootproj -> lib-a
// -> lib-core").
struct stack_entry {
    std::string path;
    std::string name;
};

struct path_dep_merger {
    vcpm::manifest::model* root;
    std::string root_dir;          // canonical root manifest directory
    std::string root_manifest_s;   // origin prefix for root-level complaints
    // Target-name claim ledger: name -> claiming manifest's package name.
    std::map<std::string, std::string> claimed_by;
    // Cycle guard: canonical manifest paths on the expansion stack.
    std::vector<stack_entry> stack;
    // Merged-set guard: canonical manifest paths already lowered (diamonds
    // merge once).
    std::set<std::string> visited;
    // Ambient lib names lowered from path deps, in merge order (deterministic:
    // dep maps are sorted). Injected into every app/test target's deps.
    std::vector<std::string> ambient_libs;
    // Fully-formed diagnostic lines. Origin lives IN the line (root manifest
    // for root-level complaints, the DEP's own manifest:line:col for schema
    // death) — printed verbatim, never double-prefixed.
    std::vector<std::string> errors;
    // V18-R1: where the CMake bridge writes its resolved flags. Null at the
    // install/doctor sites (the bridge still BUILDS there — one law, no
    // drift — but the flags are consumed only where the graph is generated).
    std::map<std::string, vcpm::ninja::external_dep_flags>* ext_out = nullptr;
    // V21-R1: the transitive graph's context — the lock (the pin hierarchy's
    // middle law), the pins ledger (the evidence channel: nested git
    // resolutions ride the SAME vcpm.lock the root's do), and THE DIAMOND
    // LEDGER (one package name, one version — dep_graph.hpp's law).
    const vcpm::lockfile::model* lock = nullptr;
    std::map<std::string, vcpm::lockfile::git_pin>* pins_out = nullptr;
    vcpm::dep_graph::ledger ledger;
    // V21-R2: the platform identity — the dep manifests' when-blocks fold
    // under the ROOT's axis (merge_one, at merge time, ONE law).
    const platform_id* plat = nullptr;
    // V21-R3: the topology's evidence — package -> the dep keys it declares
    // (law 5), target -> its lowering package (law 1), dep key -> dep
    // manifest name (alias_: a key and the manifest's own name may differ —
    // registry forwarding's own habit).
    std::map<std::string, std::vector<std::string>> pkg_deps;
    std::map<std::string, std::string> target_pkg;
    std::map<std::string, std::string> alias_;
    // V21-R4: the inverse alias — package (manifest name) -> its first
    // cache name (the lock's namespace). The graph export keys by it.
    std::map<std::string, std::string> name_to_key_;
    // V21-R4: the consumed dirs — the fresh resolution's own directory (the
    // cache checkout online, the vendor dir offline). The converge path
    // rides it: the cache path would not exist offline.
    std::map<std::string, fs::path> resolved_dirs;

    void merge_one(const std::string& dep_dir_s, const std::string& dep_key) {
        std::error_code ec;
        const fs::path canon_dir = fs::canonical(dep_dir_s, ec);
        if (ec) {
            errors.push_back(root_manifest_s + ": error: path dep has no "
                                           "vcpm.json at \"" +
                             dep_dir_s + "\"");
            return;
        }
        const fs::path dep_manifest = canon_dir / "vcpm.json";
        const std::string manifest_s = dep_manifest.string();
        std::error_code mec;
        if (!fs::is_regular_file(dep_manifest, mec)) {
            errors.push_back(root_manifest_s + ": error: path dep has no "
                                           "vcpm.json at \"" +
                             dep_dir_s + "\"");
            return;
        }
        // V21-R1: THE CYCLE CHECK COMES FIRST — a revisit that is BOTH on
        // the active stack AND visited is a CYCLE (A -> B -> A), not a
        // diamond. The visited check alone would return silently at a cycle
        // revisit (the latent gap this rung closes): a cycle is a cycle
        // wherever it is born.
        for (const auto& se : stack) {
            if (se.path != manifest_s) continue;
            // Cycle: name the chain, from the first visit onward.
            std::string chain;
            bool seen = false;
            for (const auto& entry : stack) {
                if (entry.path == manifest_s) seen = true;
                if (seen) {
                    if (!chain.empty()) chain += " -> ";
                    chain +=
                        fs::path(entry.path).parent_path().filename().string();
                }
            }
            chain +=
                " -> " + fs::path(manifest_s).parent_path().filename().string();
            errors.push_back(root_manifest_s + ": error: path-dep cycle: " +
                             chain);
            return;
        }
        if (visited.count(manifest_s)) return; // diamond: merged once
        visited.insert(manifest_s);
        stack.push_back({manifest_s, ""});

        std::ifstream in(dep_manifest, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        // V21: the nested flag — a dep manifest REFERENCES the root's
        // registry table; its existence check is the merger's jurisdiction
        // (resolve_nested), not the parser's. V21-R2: NOT const — the
        // when-fold below mutates the dep manifest's targets in place.
        auto dvr = vcpm::manifest::validate(ss.str(), manifest_s, true);
        if (!dvr.ok) {
            // The dep's OWN schema died: the DEP's file:line:col is the
            // origin — total parser, honest provenance, no mystery.
            for (const auto& e : dvr.errors)
                errors.push_back(manifest_s + ":" + std::to_string(e.line) +
                                 ":" + std::to_string(e.col) + ": error: " +
                                 e.message);
            stack.pop_back();
            visited.erase(manifest_s);
            return;
        }
        // The frame's package name — the provenance chains' vocabulary.
        stack.back().name = dvr.manifest.name;

        // V21-R3: the alias law — the dep KEY and the dep manifest's own
        // name may differ (registry forwarding's habit); the topology's
        // edges translate through this map. V21-R4: the inverse rides too
        // (the graph export keys by cache name — the lock's namespace).
        if (!dep_key.empty()) {
            alias_[dep_key] = dvr.manifest.name;
            if (!name_to_key_.count(dvr.manifest.name))
                name_to_key_[dvr.manifest.name] = dep_key;
        }

        // V21-R2: THE WHEN-BLOCK FOLD ON DEP MANIFESTS — one law
        // (merge_when_blocks, the root's own fold), under the ROOT's
        // platform identity, AT MERGE TIME: the folded src then rides law 1's
        // coordinate rewrite like any other, the folded deps ride law 5
        // (path recursion / resolve_nested / the vcpkg channel), and the
        // block is CONSUMED below (the generate-time root fold must never
        // fold it twice — a second fold would double the src channel).
        merge_when_blocks(dvr.manifest, *plat);

        // Law 2: dep coordinates -> project-root coordinates.
        std::error_code rec;
        const std::string rel =
            fs::relative(canon_dir, fs::path(root_dir), rec).generic_string();
        const std::string prefix = rec ? std::string() : rel;

        // Law 1: only lib targets lower; their names must be unclaimed.
        for (const auto& t : dvr.manifest.targets) {
            if (t.type != "lib") continue;
            auto it = claimed_by.find(t.name);
            if (it != claimed_by.end()) {
                errors.push_back(root_manifest_s +
                                 ": error: target \"" + t.name +
                                 "\" is claimed by both \"" + it->second +
                                 "\" and \"" + dvr.manifest.name +
                                 "\" — one namespace, one truth");
                continue;
            }
            claimed_by[t.name] = dvr.manifest.name;
            // V21-R3: the target's lowering package — the topology's
            // grouping key (the ambient order sorts by it).
            target_pkg[t.name] = dvr.manifest.name;
            vcpm::manifest::target merged = t;
            // V21-R2: the block is CONSUMED — folded above, or honestly
            // non-matching; the generate-time root fold must never see it
            // again.
            merged.when.clear();
            for (auto& s : merged.src) s = rewrite_dep_pattern(s, prefix);
            for (auto& s : merged.include_dirs)
                s = rewrite_dep_pattern(s, prefix);
            for (auto& s : merged.public_include_dirs)
                s = rewrite_dep_pattern(s, prefix);
            root->targets.push_back(std::move(merged));
            ambient_libs.push_back(t.name);
        }

        // Law 5: the dep's own deps. Path-kind ones recurse (transitive
        // consumption); git/registry ones ride the V21 transitive resolver
        // (the root's own lowering law, at EVERY depth); vcpkg-channel ones
        // join the root's map, first-wins.
        for (const auto& kv : dvr.manifest.deps) {
            // V21-R3: the topology's edge — a dep that LOWERS (path/git/
            // registry) is a package edge: this package's targets precede
            // the dep's targets on the link line (the linker's
            // left-to-right law).
            if (kv.second.source_kind == "path" ||
                kv.second.source_kind == "git" ||
                kv.second.source_kind == "registry")
                pkg_deps[dvr.manifest.name].push_back(kv.first);
            if (kv.second.source_kind == "path") {
                std::error_code nec;
                const fs::path nested =
                    fs::path(canon_dir) / kv.second.source_path;
                const fs::path nested_canon = fs::canonical(nested, nec);
                if (nec) {
                    errors.push_back(manifest_s + ": error: path dep \"" +
                                     kv.first + "\" has no vcpm.json at \"" +
                                     kv.second.source_path + "\"");
                } else {
                    merge_one(nested_canon.string(), kv.first);
                }
                continue;
            }
            // V21-R1: THE TRANSITIVE GIT/REGISTRY DEMANDS — the recursion
            // the root's own resolve law extends to EVERY depth.
            if (kv.second.source_kind == "git" ||
                kv.second.source_kind == "registry") {
                resolve_nested(kv.first, kv.second, manifest_s);
                continue;
            }
            if (!kv.second.source_kind.empty()) {
                errors.push_back(root_manifest_s + ": error: dep \"" + kv.first +
                                 "\" in " + manifest_s + ": source kind \"" +
                                 kv.second.source_kind +
                                 "\" is not yet resolvable");
                continue;
            }
            if (!root->deps.count(kv.first))
                root->deps[kv.first] = kv.second;
        }

        stack.pop_back();
    }

    // V21-R1: THE TRANSITIVE GIT/REGISTRY DEMAND — the recursion the root's
    // own resolve law extends to EVERY depth. Registry kinds compose through
    // the ROOT's registry table (registries are root-level declarations — a
    // nested manifest may not invent one; a vcpkg-kind registry lowers to
    // the vcpkg channel, first-wins). Git kinds ride THE DIAMOND LEDGER:
    // fresh → clone through the SAME law as the root's + record; present →
    // converge / override / conflict. The cache checkout is then consumed as
    // a path dep — the ONE lowering law (the merger never knowing git was
    // ever a thing).
    void resolve_nested(const std::string& name,
                        const vcpm::manifest::dep_spec& spec,
                        const std::string& origin_manifest) {
        std::string url = spec.source_git;
        const std::string pin = spec.source_pin;
        const bool pin_is_tag = spec.source_pin_is_tag;
        if (spec.source_kind == "registry") {
            const auto rit = root->registries.find(spec.source_registry);
            if (rit == root->registries.end()) {
                errors.push_back(origin_manifest + ": error: dep \"" + name +
                                 "\": registry \"" + spec.source_registry +
                                 "\" is not declared (registries are"
                                 " root-level declarations)");
                return;
            }
            if (rit->second.kind == "vcpm-git") {
                // The composed-url law (the root's resolve law, verbatim).
                url = rstrip_trailing_slashes(rit->second.url) + "/" +
                      spec.source_package;
            } else {
                // vcpkg-kind registry: the vcpkg channel (first-wins, the
                // root map's own law).
                if (!root->deps.count(name))
                    root->deps[name] = vcpm::manifest::dep_spec{};
                return;
            }
        }
        // The name law (the cache directory's own law — the root's resolve
        // law, verbatim).
        if (name.find('/') != std::string::npos ||
            name.find('\\') != std::string::npos || name == "." ||
            name == "..") {
            errors.push_back(origin_manifest + ": error: git dep \"" + name +
                             "\": the name must be a single path component"
                             " (it names the cache directory)");
            return;
        }
        // THE CHAIN: the stack's package names + this dep (the provenance
        // law — the conflict's vocabulary).
        std::vector<std::string> chain;
        for (const auto& se : stack) chain.push_back(se.name);
        chain.push_back(name);

        if (!ledger.has(name)) {
            // Fresh: clone/checkout/evidence through the SAME law as the
            // root's git channel (clone_git_package — one law, every depth).
            vcpm::lockfile::git_pin evidence;
            fs::path consumed;
            std::vector<std::string> gerr;
            if (!clone_git_package(fs::path(root_dir), name, url, pin,
                                   pin_is_tag,
                                   lock ? *lock : vcpm::lockfile::model{},
                                   origin_manifest, evidence, consumed, gerr)) {
                for (auto& e : gerr) errors.push_back(e);
                return;
            }
            ledger.record(name, url, evidence.rev, pin, chain);
            // The evidence rides the SAME lock the root's do (the install
            // path's lock write is guarded by !git_pins.empty() — nested
            // pins flow in automatically).
            if (pins_out && !evidence.rev.empty()) (*pins_out)[name] = evidence;
            // V21-R4: the consumed dir — the converge path rides it (the
            // offline lane's vendor dir is NOT the cache path).
            resolved_dirs[name] = consumed;
            merge_one(consumed.string(), name);
            return;
        }
        // THE LEDGER: converge / override / conflict. The tag pin resolves
        // in the CACHE (the clone carries every tag — git's own words).
        vcpm::dep_graph::demand d;
        d.url = url;
        d.pin = pin;
        d.chain = chain;
        if (!pin.empty() && pin_is_tag) {
            d.pin_sha = resolve_tag_in_cache(name, pin);
            if (d.pin_sha.empty()) {
                errors.push_back(origin_manifest + ": error: dep \"" + name +
                                 "\": cannot resolve pin \"" + pin + "\" in \"" +
                                 url + "\"");
                return;
            }
        } else {
            d.pin_sha = pin; // a rev pin IS the sha; "" = unpinned
        }
        std::string cmsg;
        if (ledger.check(name, d, cmsg) == vcpm::dep_graph::verdict::conflict) {
            errors.push_back(root_manifest_s + ": error: " + cmsg);
            return;
        }
        // converge/override: the resolution stands — the merge rides the
        // dir the fresh resolution CONSUMED (V21-R4: the offline lane's
        // vendor dir is not the cache path; root-seeded packages fall back
        // to the cache — resolve_git_deps cloned them before the merge).
        const auto rd = resolved_dirs.find(name);
        merge_one(rd != resolved_dirs.end()
                      ? rd->second.string()
                      : (fs::path(root_dir) / ".dependencies" / "vcpm" / name)
                            .string(),
                  name);
    }

    // The tag resolver: a demanded tag in the CACHE. "" = unresolvable (the
    // honest death names the pin — the clone path's own words).
    std::string resolve_tag_in_cache(const std::string& name,
                                     const std::string& tag) {
        const std::string dir =
            (fs::path(root_dir) / ".dependencies" / "vcpm" / name).string();
        const auto r = capture("git -C '" + dir +
                               "' rev-parse --verify --quiet '" + tag +
                               "^{commit}'");
        return r.code == 0 ? trim(r.out) : std::string();
    }

    // V18-R1: THE CMAKE BRIDGE — a dep dir with CMakeLists.txt and NO
    // vcpm.json is a legacy black-box: cmake configures + builds + installs
    // it out-of-tree into .dependencies/ext-cmake/<pkg>/, and the INSTALLED
    // tree rides the compile+link edges. CMakeLists.txt is NEVER parsed —
    // cmake evaluates its own macros; the root build.ninja DAG never sees
    // the dep's internals (complete isolation, the spec's own words).
    //
    // The two consumption channels (the spec's own): pkg-config WHEN the
    // install tree emits a .pc (the dep's OWN flags ride verbatim — its
    // Cflags/Libs are the truth, not ours), static-archive DISCOVERY
    // otherwise (-I<install>/include + -L<install>/lib + one -l per lib*.a,
    // sorted — determinism is a law). A dep with NEITHER manifest never
    // reaches here (merge_one's old death stands).
    void bridge_one(const std::string& dep_dir_s, const std::string& pkg) {
        // THE PROBE LAW: cmake absent dies honestly naming the tool (the
        // --lint clang-tidy gate's own posture).
        if (!have_command("cmake")) {
            errors.push_back(root_manifest_s + ": error: cmake dep \"" + pkg +
                             "\" requires cmake on PATH (install it, or give"
                             " the dep a vcpm.json)");
            return;
        }
        const fs::path landing =
            fs::path(root_dir) / ".dependencies" / "ext-cmake" / pkg;
        const fs::path build_dir = landing / "build";
        const fs::path install_dir = landing / "install";
        std::error_code ec;
        fs::create_directories(build_dir, ec);
        if (ec) {
            errors.push_back(root_manifest_s + ": error: cannot create " +
                             build_dir.string());
            return;
        }
        // Configure: the install prefix + BUILD_TESTING=OFF (the spec's own
        // words). The V14 cross compiler rides when the axis is live — a
        // cmake dep must honor the project's declared toolchain (the full
        // cflags/ldflags propagation awaits a failing test demanding it;
        // the compiler pair is the load-bearing half TODAY).
        std::string cmd = "cmake -S '" + dep_dir_s + "' -B '" +
                          build_dir.string() + "' -DCMAKE_INSTALL_PREFIX='" +
                          install_dir.string() + "' -DBUILD_TESTING=OFF";
        if (g_target_axis) {
            if (!g_target.cxx.empty())
                cmd += " -DCMAKE_CXX_COMPILER='" + g_target.cxx + "'";
            if (!g_target.cc.empty())
                cmd += " -DCMAKE_C_COMPILER='" + g_target.cc + "'";
        }
        // capture_cmd APPENDS into its buffer — every stage gets a CLEAN
        // one (the stale-buffer trap: a reused buffer leaked the configure
        // log into the flags, and the flags into the graph — the graph pin
        // caught it, the ninja parse error was the messenger).
        std::string out;
        if (capture_cmd(cmd, out) != 0) {
            // THE DEBUG GOLD: the captured cmake log rides the diagnostic
            // verbatim — a configure failure without its log is a mystery.
            errors.push_back(root_manifest_s + ": error: cmake configure"
                             " failed for dep \"" + pkg + "\":\n" +
                             trim(out));
            return;
        }
        out.clear();
        if (capture_cmd("cmake --build '" + build_dir.string() + "'",
                        out) != 0) {
            errors.push_back(root_manifest_s + ": error: cmake build failed"
                             " for dep \"" + pkg + "\":\n" + trim(out));
            return;
        }
        out.clear();
        if (capture_cmd("cmake --install '" + build_dir.string() + "'",
                        out) != 0) {
            errors.push_back(root_manifest_s + ": error: cmake install"
                             " failed for dep \"" + pkg + "\":\n" +
                             trim(out));
            return;
        }

        // THE CONSUMPTION CHANNELS. First: pkg-config, when the install tree
        // emits a .pc — <pkg>.pc by name, else the SOLE .pc under
        // lib/pkgconfig (ambiguity dies honestly, never a coin flip).
        const fs::path pc_dir = install_dir / "lib" / "pkgconfig";
        std::string pc_name;
        if (fs::is_regular_file(pc_dir / (pkg + ".pc"), ec)) {
            pc_name = pkg;
        } else {
            std::vector<std::string> pcs;
            for (const auto& e : fs::directory_iterator(pc_dir, ec))
                if (e.path().extension() == ".pc")
                    pcs.push_back(e.path().stem().string());
            if (pcs.size() == 1) {
                pc_name = pcs[0];
            } else if (pcs.size() > 1) {
                std::string list;
                for (const auto& p : pcs) {
                    if (!list.empty()) list += ", ";
                    list += p;
                }
                errors.push_back(root_manifest_s + ": error: cmake dep \"" +
                                 pkg + "\" installed ambiguous pkg-config"
                                 " files (" + list + "); expected \"" +
                                 pkg + ".pc\" or exactly one");
                return;
            }
        }
        if (!pc_name.empty()) {
            const std::string base = "PKG_CONFIG_PATH='" + pc_dir.string() +
                                     "' pkg-config ";
            vcpm::ninja::external_dep_flags flags;
            out.clear();
            if (capture_cmd(base + "--cflags '" + pc_name + "'", out) != 0) {
                errors.push_back(root_manifest_s + ": error: pkg-config"
                                 " cannot resolve bridged dep \"" + pkg +
                                 "\": " + trim(out));
                return;
            }
            flags.cflags = trim(out);
            out.clear();
            if (capture_cmd(base + "--libs '" + pc_name + "'", out) != 0) {
                errors.push_back(root_manifest_s + ": error: pkg-config"
                                 " cannot resolve bridged dep \"" + pkg +
                                 "\": " + trim(out));
                return;
            }
            flags.libs = trim(out);
            if (ext_out) (*ext_out)[pkg] = std::move(flags);
            return;
        }
        // Second: static-archive discovery (the spec's own fallback). The
        // install lib dir yields -L once + one -l per lib*.a, sorted. Shared
        // libraries and header-only installs die honestly — their
        // consumption (rpath / include-only) awaits a failing test.
        vcpm::ninja::external_dep_flags flags;
        flags.cflags = "-I" + (install_dir / "include").string();
        std::vector<std::string> libs;
        for (const auto& e : fs::directory_iterator(install_dir / "lib", ec)) {
            const std::string fn = e.path().filename().string();
            if (fn.size() >= 6 && fn.compare(0, 3, "lib") == 0 &&
                fn.compare(fn.size() - 2, 2, ".a") == 0)
                libs.push_back(fn.substr(3, fn.size() - 5));
        }
        if (libs.empty()) {
            errors.push_back(root_manifest_s + ": error: cmake dep \"" + pkg +
                             "\" installed no static archive under " +
                             (install_dir / "lib").string() +
                             " (shared/header-only consumption awaits a"
                             " later rung)");
            return;
        }
        std::sort(libs.begin(), libs.end()); // determinism is a law
        flags.libs = "-L" + (install_dir / "lib").string();
        for (const auto& l : libs) flags.libs += " -l" + l;
        if (ext_out) (*ext_out)[pkg] = std::move(flags);
    }
};

} // namespace

// --- V13-R3: registry deps — the forwarding law --------------------------------
//
// A root-level dep value {"registry": name, "package": pkg} forwards to a
// DECLARED registry. Two kinds, two laws:
//   - vcpm-git: the registry IS a directory tree of package sub-repos. The
//     wire url composes base + "/" + package (ALL trailing slashes stripped,
//     exactly one separator joined); the dep is rewritten IN PLACE to git-
//     kind, so R2's clone/pin-hierarchy/lock-evidence/lowering applies
//     unchanged. The lock key stays the MANIFEST key; the evidence url is
//     the composed url.
//   - vcpkg: the dep forwards as a bare name — and the KEY is already the
//     package name (the parse-time rename law). Lowering to the vcpkg
//     channel here makes it ride the wire like any string-form dep.
// Nested (transitive) registry deps still die in the merger — root-level
// scope only, mirroring R2's git scope. The parse law already killed
// undeclared registries and pin contradictions; this is the resolution
// law, not the validation law.

std::string rstrip_trailing_slashes(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

bool resolve_registry_deps(vcpm::manifest::model& root,
                          const std::string& origin) {
    std::vector<std::string> errors;
    for (auto& kv : root.deps) {
        vcpm::manifest::dep_spec& spec = kv.second;
        if (spec.source_kind != "registry") continue;
        const auto reg_it = root.registries.find(spec.source_registry);
        if (reg_it == root.registries.end()) {
            // The parse law already died on this; the safety net stays.
            errors.push_back(origin + ": error: dep \"" + kv.first +
                             "\": registry \"" + spec.source_registry +
                             "\" is not declared");
            continue;
        }
        const auto& rd = reg_it->second;
        if (rd.kind == "vcpm-git") {
            // The composed-url law: strip ALL trailing slashes, join with
            // exactly one separator. IN PLACE: resolve_git_deps (wired after
            // this call) clones, pins, locks, lowers — unchanged.
            spec.source_kind = "git";
            spec.source_git =
                rstrip_trailing_slashes(rd.url) + "/" + spec.source_package;
        } else {
            // vcpkg kind: lower to the vcpkg channel. The key IS the
            // package name (parse-time rename law); the registry form
            // carries no version spec, so the wire dep is bare.
            spec.source_kind.clear();
            spec.source_registry.clear();
            spec.source_package.clear();
        }
    }
    if (!errors.empty()) {
        for (const auto& e : errors) std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    return true;
}

// --- V13-R2: git deps — the git channel's node_modules -------------------------
//
// A root-level dep value {"git": url, "tag"|"rev": pin} names a Git package.
// resolve_git_deps clones/fetches each into <root>/.dependencies/vcpm/<name>/,
// checks out the demanded commit, and records the evidence (full sha, verbatim
// from `git rev-parse HEAD` — never from hope). The pin hierarchy, npm's own
// law:
//   a. a manifest "rev" pin WINS over the lock — explicit commit intent;
//   b. otherwise the lock's commit WINS — tags move, the lock does not;
//   c. otherwise local truth: the tag resolves in the cache, or HEAD when
//      unpinned — no fetch without a pin asking for more.
// A lock url that contradicts the manifest dies naming both. After resolution
// each entry is rewritten IN PLACE to path-kind, so merge_path_deps consumes
// it transparently — one lowering law, zero merger changes.
//
// Registry kinds stay refused here (V13-R3 answers them); nested git deps
// inside dep manifests die in the merger (R2 scope: root-level git only).
// Local file:// fixtures need no network — git is the transport.

// V21-R1: THE TRANSITIVE RESOLUTION LAW — clone/checkout/evidence ONE git
// package through the SAME code path the root's git channel rides: the pin
// hierarchy (manifest rev > lock > local truth), the lock url cross-check,
// the offline lane, the name law. `consumed` receives the directory to
// consume (the cache checkout, or the vendored dir offline); `evidence`
// receives the git pin evidence (EMPTY offline — the vendored bytes ARE the
// truth, never a fabricated pin). The merger's nested demands ride this one
// law (one lowering law, every depth).
bool clone_git_package(const fs::path& root_dir, const std::string& name,
                       const std::string& url, const std::string& pin,
                       bool pin_is_tag, const vcpm::lockfile::model& lock,
                       const std::string& origin,
                       vcpm::lockfile::git_pin& evidence_out,
                       fs::path& consumed_out,
                       std::vector<std::string>& errors) {
    std::error_code ec;
    const fs::path git_dir = root_dir / ".dependencies" / "vcpm";

    // The sacred clean law, enforced at the point of the WRITE: the clone
    // target is ONE path component below .dependencies/vcpm/ — a dep name
    // carrying separators cannot escape the cache.
    if (name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos || name == "." ||
        name == "..") {
        errors.push_back(origin + ": error: git dep \"" + name +
                         "\": the name must be a single path component "
                         "(it names the cache directory)");
        return false;
    }

    const fs::path dest = git_dir / name;

    // The lock cross-check: a url contradiction dies naming both.
    const auto lit = lock.git.find(name);
    if (lit != lock.git.end() && lit->second.url != url) {
        errors.push_back(origin + ": error: git dep \"" + name +
                         "\": the lock pins \"" + lit->second.url +
                         "\" but the manifest declares \"" + url +
                         "\" — one dep, one truth");
        return false;
    }

    // V16-R4: THE OFFLINE LANE — the vendored copy IS the truth: no
    // git, no network, no clones. <vendor-dir>/<name>/ is consumed IN
    // PLACE (the SAME lowering law: path-kind, merger-transparent). The
    // lock's url cross-check above still runs; the lock's rev is
    // unverifiable without git — the vendored bytes are the evidence,
    // never a fabricated pin (evidence stays EMPTY: the install path's
    // lock write is guarded by !git_pins.empty(), so the existing lock
    // survives honest offline runs).
    if (g_offline) {
        if (g_vendor_dir.empty()) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": --offline forbids clones; pass"
                             " --vendor-dir <dir> holding the"
                             " pre-fetched source");
            return false;
        }
        const fs::path vendor_src = fs::path(g_vendor_dir) / name;
        std::error_code vec;
        if (!fs::is_directory(vendor_src, vec)) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": not vendored — \"" +
                             vendor_src.string() +
                             "\" is missing (--offline resolves from"
                             " --vendor-dir only)");
            return false;
        }
        consumed_out = vendor_src;
        return true;
    }

    // The pin hierarchy: manifest rev > lock > local truth.
    std::string want; // the commit we demand; "" = local HEAD is truth
    if (!pin.empty() && !pin_is_tag) {
        want = pin; // LAW a: an explicit rev beats the lock
    } else if (lit != lock.git.end()) {
        want = lit->second.rev; // LAW b: the lock holds across moved tags
    } else if (!pin.empty()) {
        want = pin; // LAW c: the tag resolves in the cache, locally
    }

    // The checkout: clone if missing; a non-repo is honest death.
    const bool is_repo = fs::is_directory(dest / ".git", ec);
    ec.clear();
    const bool exists = fs::exists(dest, ec);
    if (!is_repo) {
        if (exists) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": cached checkout \"" + dest.string() +
                             "\" is not a git repository");
            return false;
        }
        std::error_code cec;
        fs::create_directories(git_dir, cec);
        if (cec) {
            errors.push_back(origin + ": error: cannot create " +
                             git_dir.string() + ": " + cec.message());
            return false;
        }
        const auto cr = capture("git clone --quiet '" + url + "' '" +
                                dest.string() + "'");
        if (cr.code != 0) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": cannot clone \"" + url + "\"");
            const std::string words = trim(cr.out);
            if (!words.empty()) errors.push_back("git: " + words);
            return false;
        }
    }

    // Resolve the demanded commit: offline first, fetch only on failure.
    // A pin is an ASK for more than the cache holds; an unpinned manifest
    // asks for nothing — the cache IS the truth (law c).
    if (!want.empty()) {
        const auto chk = capture("git -C '" + dest.string() +
                                 "' rev-parse --verify --quiet '" + want +
                                 "^{commit}'");
        if (chk.code != 0) {
            // The cache lacks it: fetch from origin, then ask once more.
            capture("git -C '" + dest.string() + "' fetch --quiet origin");
            const auto retry = capture("git -C '" + dest.string() +
                                       "' rev-parse --verify --quiet '" +
                                       want + "^{commit}'");
            if (retry.code != 0) {
                errors.push_back(origin + ": error: git dep \"" + name +
                                 "\": cannot resolve pin \"" + want +
                                 "\" in \"" + url + "\"");
                return false;
            }
        }
        const auto co = capture("git -C '" + dest.string() +
                                "' checkout --force --quiet '" + want +
                                "'");
        if (co.code != 0) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": cannot check out \"" + want + "\"");
            const std::string words = trim(co.out);
            if (!words.empty()) errors.push_back("git: " + words);
            return false;
        }
    }

    // The evidence: HEAD, verbatim. An unborn HEAD (an empty remote) dies
    // with git's own words.
    const auto ev = capture("git -C '" + dest.string() + "' rev-parse HEAD");
    if (ev.code != 0) {
        errors.push_back(origin + ": error: git dep \"" + name + "\": \"" +
                         dest.string() + "\" holds no HEAD evidence");
        const std::string words = trim(ev.out);
        if (!words.empty()) errors.push_back("git: " + words);
        return false;
    }
    evidence_out.url = url;
    evidence_out.rev = trim(ev.out);
    if (evidence_out.rev.empty()) {
        errors.push_back(origin + ": error: git dep \"" + name +
                         "\": git produced no HEAD evidence");
        return false;
    }
    consumed_out = dest;
    return true;
}

bool resolve_git_deps(vcpm::manifest::model& root, const std::string& origin,
                      const fs::path& root_dir,
                      const vcpm::lockfile::model& lock,
                      std::map<std::string, vcpm::lockfile::git_pin>& pins_out) {
    std::vector<std::string> errors;

    for (auto& kv : root.deps) {
        const std::string& name = kv.first;
        vcpm::manifest::dep_spec& spec = kv.second;
        if (spec.source_kind != "git") continue;

        vcpm::lockfile::git_pin evidence;
        fs::path consumed;
        if (!clone_git_package(root_dir, name, spec.source_git,
                               spec.source_pin, spec.source_pin_is_tag,
                               lock, origin, evidence, consumed, errors))
            continue;

        // The evidence rides the lock (offline: it stays untouched — the
        // vendored bytes are the truth, never a fabricated pin).
        if (!evidence.rev.empty()) pins_out[name] = std::move(evidence);

        // ONE LOWERING LAW: the entry becomes path-kind, IN PLACE — the
        // merger consumes it without ever knowing git happened. Online:
        // the cache's root-relative path; offline: the vendor dir in place.
        spec.source_kind = "path";
        spec.source_path = g_offline ? consumed.string()
                                     : ".dependencies/vcpm/" + name;
        spec.source_git.clear();
        spec.source_pin.clear();
        spec.source_pin_is_tag = false;
    }

    if (!errors.empty()) {
        for (const auto& e : errors) std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    return true;
}

// Merge every path-kind dep of the root model, transitively. Returns false
// (with fully-formed diagnostics printed) when a dep manifest is missing,
// schema-broken, the graph cycles, or a target name collides. On success the
// root model IS the merged graph: dep lib targets ride alongside the root's
// own, app/test targets carry the ambient lib names in their deps, and m.deps
// holds only vcpkg-channel entries.
bool merge_path_deps(vcpm::manifest::model& root,
                     const std::string& root_manifest,
                     std::map<std::string, vcpm::ninja::external_dep_flags>*
                         ext_out,
                     const vcpm::lockfile::model* lock,
                     std::map<std::string, vcpm::lockfile::git_pin>*
                         git_pins,
                     const platform_id& plat,
                     std::map<std::string, std::vector<std::string>>*
                         graph_out) {
    path_dep_merger merger;
    merger.root = &root;
    merger.root_manifest_s = root_manifest;
    merger.ext_out = ext_out;
    // V21-R2: the platform identity the DEP manifests' when-blocks fold
    // under — the ROOT's own axis (one identity, every manifest; an empty
    // identity matches nothing: honest non-match, never a fabricated one).
    merger.plat = &plat;
    // V21-R1: the transitive graph's context — the lock (the pin
    // hierarchy's middle law), the pins ledger (the evidence channel), and
    // the DIAMOND LEDGER seeded from the root's OWN git resolutions: the
    // root's declaration is the explicit override for the entire graph
    // (the Commander's ruling — Cargo/npm law).
    merger.lock = lock;
    merger.pins_out = git_pins;
    if (git_pins)
        for (const auto& kv : *git_pins)
            merger.ledger.seed_root(kv.first, kv.second.url, kv.second.rev,
                                    {root.name, kv.first});
    std::error_code ec;
    const fs::path root_manifest_abs = fs::canonical(root_manifest, ec);
    merger.root_dir = ec
                          ? fs::path(root_manifest).parent_path().string()
                          : root_manifest_abs.parent_path().string();
    if (merger.root_dir.empty()) merger.root_dir = ".";
    // Seed the claim ledger + cycle stack with the root's own manifest: a
    // path dep naming the root itself is a cycle, and the root's targets own
    // their names in the one namespace. The frame carries the root's package
    // name — the provenance chains' vocabulary.
    for (const auto& t : root.targets) merger.claimed_by[t.name] = root.name;
    if (!ec) merger.stack.push_back({root_manifest_abs.string(), root.name});

    // git/registry kinds die honestly HERE, at the root's own declaration —
    // before any filesystem truth is consulted (V13-R2/R3 answers them).
    std::vector<std::pair<std::string, vcpm::manifest::dep_spec>> path_entries;
    for (const auto& kv : root.deps) {
        if (kv.second.source_kind.empty()) continue; // vcpkg channel: guard
        // V15-R3: the sdk channel consumes its OWN kind — merge_path_deps
        // is not their jurisdiction (resolve_sdk_deps owns them, and runs
        // AFTER the when-block fold). V25-R4: the prebuilt kind rides the
        // SAME carve-out — the vendor lane (resolve_sdk_deps's dispatch)
        // owns both channels; the install lane erases prebufts even
        // EARLIER (resolve_prebuilt_deps, before this function).
        if (kv.second.source_kind == "sdk" ||
            kv.second.source_kind == "prebuilt")
            continue;
        if (kv.second.source_kind != "path") {
            merger.errors.push_back(
                root_manifest + ": error: dep \"" + kv.first +
                "\": source kind \"" + kv.second.source_kind +
                "\" is not yet resolvable");
            continue;
        }
        path_entries.push_back(kv);
    }
    for (const auto& kv : path_entries) {
        std::error_code dec;
        const fs::path dep_dir =
            fs::path(merger.root_dir) / kv.second.source_path;
        const fs::path canon = fs::canonical(dep_dir, dec);
        if (dec) {
            merger.errors.push_back(root_manifest + ": error: path dep \"" +
                                    kv.first + "\" has no vcpm.json at \"" +
                                    kv.second.source_path + "\"");
            continue;
        }
        // V18-R1: THE CMAKE BRIDGE — no vcpm.json + CMakeLists.txt = a
        // legacy black-box: bridge it (out-of-tree cmake into
        // .dependencies/ext-cmake/<pkg>/), never parse its scripts. A dep
        // with NEITHER manifest falls through to merge_one's old honest
        // death — the bridge did not soften it. Git-kind deps arrive here
        // as path-kind (resolve_git_deps lowered them), so the git channel
        // rides this ONE law (the spec's "Git or path", one code path).
        std::error_code vce;
        if (!fs::is_regular_file(canon / "vcpm.json", vce) &&
            fs::is_regular_file(canon / "CMakeLists.txt", vce)) {
            merger.bridge_one(canon.string(), kv.first);
            continue;
        }
        merger.merge_one(canon.string(), kv.first);
    }

    // Law 5: path-kind entries are CONSUMED — the vcpkg channel never sees
    // them. (git/registry entries already died above; the map keeps only
    // vcpkg-channel truth.)
    for (auto it = root.deps.begin(); it != root.deps.end();)
        if (it->second.source_kind == "path")
            it = root.deps.erase(it);
        else
            ++it;

    // V21-R3: TOPOLOGICAL AMBIENT ORDER — the link line's law: the linker
    // scans archives left-to-right; a member pulled from an archive can
    // only be resolved by archives AFTER it. Merge order is NOT
    // topological — the verified pain: a one-sided cross-reference (only
    // lib-b references core; lib-a doesn't) died "undefined reference to
    // core_add" because libcore.a was scanned before libb_lib.a was ever
    // pulled. Every package's archives now come BEFORE the archives they
    // reference (dependents first), deterministic: Kahn over the
    // package-dep graph, merge-order tiebreak (no cross-edges: order
    // unchanged — V15's law untouched).
    {
        // Group the ambient targets by their lowering package (merge order
        // within a package). Every ambient target carries its package (law
        // 1 is the ONLY ambient push site) — the defensive skip never
        // fires and nothing can drop out.
        std::map<std::string, std::vector<std::string>> pkg_targets;
        std::map<std::string, int> merge_idx;
        int mi = 0;
        for (const auto& t : merger.ambient_libs) {
            const auto it = merger.target_pkg.find(t);
            if (it == merger.target_pkg.end()) continue; // defensive
            if (!merge_idx.count(it->second)) merge_idx[it->second] = mi++;
            pkg_targets[it->second].push_back(t);
        }
        // Edges: P -> Q ("P's targets precede Q's") for every dep P declares
        // that LOWERS. The dep key translates through the alias map (a key
        // and the dep manifest's own name may differ); a key that lowers to
        // nothing (vcpkg channel, died dep) carries no edge.
        std::map<std::string, std::vector<std::string>> edges;
        std::map<std::string, int> in_degree;
        for (const auto& kv : pkg_targets) in_degree[kv.first] = 0;
        for (const auto& kv : merger.pkg_deps) {
            if (!pkg_targets.count(kv.first)) continue;
            for (const auto& dk : kv.second) {
                const auto at = merger.alias_.find(dk);
                const std::string q =
                    at != merger.alias_.end() ? at->second : dk;
                if (q == kv.first || !pkg_targets.count(q)) continue;
                edges[kv.first].push_back(q);
                in_degree[q]++;
            }
        }
        // Kahn: process by merge order (the deterministic tiebreak).
        std::set<std::string> done;
        std::vector<std::string> ordered;
        while (done.size() < pkg_targets.size()) {
            std::string best;
            int best_idx = -1;
            for (const auto& kv : pkg_targets) {
                if (done.count(kv.first) || in_degree[kv.first] > 0) continue;
                const int idx =
                    merge_idx.count(kv.first) ? merge_idx[kv.first] : -1;
                if (best.empty() || (best_idx >= 0 && idx < best_idx)) {
                    best = kv.first;
                    best_idx = idx;
                }
            }
            if (best.empty()) {
                // Defensive backstop: a package cycle — the manifest cycle
                // check dies earlier; this is the honest gap's guard. The
                // remainder appends in merge order.
                for (const auto& kv : pkg_targets) {
                    if (done.count(kv.first)) continue;
                    done.insert(kv.first);
                    ordered.insert(ordered.end(), kv.second.begin(),
                                   kv.second.end());
                }
                break;
            }
            done.insert(best);
            ordered.insert(ordered.end(), pkg_targets[best].begin(),
                           pkg_targets[best].end());
            for (const auto& q : edges[best]) --in_degree[q];
        }
        merger.ambient_libs = ordered;
    }

    // V21-R4: THE GRAPH EXPORT — the transitive edges, keyed by cache name
    // (the lock's own namespace): package -> its dep keys (the raw demands
    // — cache names). The install's lock write attaches them to the git
    // pins (v2's "deps" member — the conditional law: no edges, v1's shape).
    if (graph_out) {
        for (const auto& kv : merger.pkg_deps) {
            const auto nk = merger.name_to_key_.find(kv.first);
            const std::string k =
                nk != merger.name_to_key_.end() ? nk->second : kv.first;
            (*graph_out)[k] = kv.second;
        }
    }

    // Ambient injection: every app/test target in the merged graph rides the
    // path-dep libs — the emitter's declared-deps resolution does the rest
    // (public includes on every compiled edge; archives / -l + rpath on every
    // link edge; the link-order law extends, unbroken: objects, internal
    // deps, path-dep libs, then the outside world).
    if (!merger.ambient_libs.empty()) {
        for (auto& t : merger.root->targets) {
            if (t.type != "app" && t.type != "test") continue;
            for (const auto& lib : merger.ambient_libs)
                if (std::find(t.deps.begin(), t.deps.end(), lib) ==
                    t.deps.end())
                    t.deps.push_back(lib);
        }
    }

    if (!merger.errors.empty()) {
        for (const auto& e : merger.errors)
            std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    return true;
}// --- V3: install — the vcpkg channel ---------------------------------------
//
// Writes the generated .dependencies/vcpkg.json, runs `vcpkg install` with cwd
// .dependencies/ and a project-local binary cache, propagates vcpkg's exit
// code, then normalizes vcpkg's vcpkg_installed/<triplet>/ into
// .dependencies/installed/<triplet>. Only .dependencies/ is ever touched —
// the sacred clean law, observed at the source.

// V12: prefix staging (defined after generate_project — it drives the build).
static int stage_project(const vcpm::manifest::model& m,
                         const std::string& manifest, const std::string& prefix,
                         const std::string& destdir, bool dry_run);

// V25-R2: THE PREBUILT CHANNEL — prebuilt-kind deps are fetched + SHA-256-
// verified HERE, then ERASED from the install map: a prebuilt archive is
// not a vcpkg port (the V15-R5 consumption law's twin — the generated wire
// never leaks one as a port name, and merge_path_deps' honest refusal never
// sees the kind). THE TAMPER LAW: a digest mismatch deletes the tainted
// archive and dies naming expected AND actual — before any lock is born
// (the lane runs before every lock-write site). THE DIGEST LAW runs FIRST
// (a missing map entry dies before a single byte is fetched); the insecure
// opt-out skips digest AND verify. The downloader is PROBED (curl — the
// probe law); the cache is .dependencies/cache/prebuilt/.
bool resolve_prebuilt_deps(
    std::map<std::string, vcpm::manifest::dep_spec>& deps,
    const fs::path& deps_dir, bool& had_prebuilt,
    const vcpm::lockfile::model* lock,
    std::map<std::string, vcpm::lockfile::prebuilt_pin>* pins_out) {
    const platform_id plat = current_platform_identity();
    for (auto it = deps.begin(); it != deps.end();) {
        if (it->second.source_kind != "prebuilt") {
            ++it;
            continue;
        }
        had_prebuilt = true;
        const std::string name = it->first;
        const vcpm::manifest::dep_spec& spec = it->second;
        // V25-R4: THE BYPASS LAW — envOverride names the env var; a SET
        // non-empty value IS the root: no download, no verification, no
        // extraction (a developer's local build substitutes cleanly — the
        // drawn spec's own words). Unset falls through to the drawn channel.
        if (!spec.prebuilt_env_override.empty()) {
            const char* val =
                std::getenv(spec.prebuilt_env_override.c_str());
            if (val && *val != '\0') {
                it = deps.erase(it);
                continue;
            }
        }
        const std::string url = vcpm::prebuilt::substitute_url(
            spec.prebuilt_url, plat.os, plat.arch, plat.triple,
            spec.prebuilt_version);
        const std::string dest =
            (deps_dir / "cache" / "prebuilt" /
             vcpm::prebuilt::cache_file_name(name, spec.prebuilt_version,
                                             url))
                .string();
        std::string digest;
        if (!spec.prebuilt_insecure) {
            const auto dg = vcpm::prebuilt::resolve_digest(
                spec.prebuilt_sha256, spec.prebuilt_sha256_map, plat.os,
                plat.arch, plat.triple);
            if (!dg.ok) {
                std::fprintf(stderr, "vcpm: error: prebuilt dep \"%s\": %s\n",
                             name.c_str(), dg.error.c_str());
                return false;
            }
            digest = dg.digest;
        }
        // V25-R5: THE CONTRADICTION LAW — the lock's recorded pin is the
        // evidence of the LAST verified resolution; a manifest digest
        // contradicting it dies FAST, naming both, BEFORE any fetch (the
        // declaration's honesty, not the bytes' — the tamper law stays the
        // bytes' law). Case-insensitive hex: the verify law's vocabulary.
        if (!digest.empty() && lock) {
            const auto pit = lock->prebuilt.find(name);
            if (pit != lock->prebuilt.end()) {
                auto lower = [](const std::string& s) {
                    std::string o;
                    for (char c : s)
                        o += static_cast<char>(
                            std::tolower(static_cast<unsigned char>(c)));
                    return o;
                };
                if (lower(digest) != lower(pit->second.sha256)) {
                    std::fprintf(stderr,
                                 "vcpm: error: prebuilt dep \"%s\": "
                                 "vcpm.lock pin sha256 contradicts the "
                                 "manifest (lock: %s, manifest: %s)\n",
                                 name.c_str(),
                                 pit->second.sha256.c_str(),
                                 digest.c_str());
                    return false;
                }
            }
        }
        // V25-R5: THE CACHE-HIT LAW — the cached archive IS the evidence:
        // zero downloads on a hit. Verification STILL runs (the tamper law
        // covers "the downloaded OR CACHED archive" — the drawn spec's
        // own words). THE OFFLINE LAW: --offline forbids downloads
        // outright; nothing cached dies fast naming the archive AND the
        // cache path (the git lane's honest-death precedent).
        std::error_code cec;
        const bool cached = fs::exists(dest, cec);
        if (g_offline && !cached) {
            std::fprintf(stderr,
                         "vcpm: error: prebuilt dep \"%s\": --offline "
                         "forbids downloads; cached archive missing: %s\n",
                         name.c_str(), dest.c_str());
            return false;
        }
        if (!cached) {
            const auto fr = vcpm::prebuilt::fetch(url, dest);
            if (!fr.ok) {
                std::fprintf(stderr,
                             "vcpm: error: prebuilt dep \"%s\": %s\n",
                             name.c_str(), fr.error.c_str());
                return false;
            }
        }
        if (!digest.empty()) {
            const auto vr = vcpm::prebuilt::verify_file(dest, digest);
            if (!vr.ok) {
                std::error_code rec;
                fs::remove(dest, rec); // THE TAMPER LAW: the archive dies
                std::fprintf(stderr,
                             "vcpm: error: prebuilt dep \"%s\": %s "
                             "(tainted archive deleted: %s)\n",
                             name.c_str(), vr.error.c_str(), dest.c_str());
                return false;
            }
        }
        // V25-R3: THE EXTRACTION — the verified archive unpacks into
        // .dependencies/prebuilt/<name>-<version>-<triple>/ (the drawn
        // layout; R4's flag lane consumes this root). THE ZIP-SLIP LAW:
        // tainted entries (leading "/" or a ".." component) die NAMING the
        // entry, BEFORE a single byte is written; the fresh-root law keeps
        // the tree deterministic. THE ROOT LAW's single source of truth:
        // prebuilt_root_dir — the build lane must agree on the path.
        const std::string extract_root =
            vcpm::prebuilt::prebuilt_root_dir(deps_dir.string(), name,
                                              spec.prebuilt_version,
                                              plat.triple);
        const auto er = vcpm::prebuilt::extract(dest, extract_root);
        if (!er.ok) {
            std::fprintf(stderr, "vcpm: error: prebuilt dep \"%s\": %s\n",
                         name.c_str(), er.error.c_str());
            return false;
        }
        // V25-R5: THE PIN EMISSION — the verified evidence rides the lock:
        // the version + the RESOLVED (substituted) url + the verified
        // digest (the drawn lockfile shape: {version, url, sha256}). An
        // insecure dep records NOTHING — no verification demanded, no
        // evidence recorded (the lockfile's evidence law).
        if (!digest.empty() && pins_out)
            (*pins_out)[name] = vcpm::lockfile::prebuilt_pin{
                spec.prebuilt_version, url, digest};
        it = deps.erase(it);
    }
    return true;
}

int cmd_install(int argc, char** argv) {
    // V14-R4: the axis is stripped FIRST — the same law execute/compdb ride:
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
    std::string prefix;   // V12: staging destination ("" = deps-only contract)
    std::string destdir;  // V16-R3: the fakeroot prefix for staged files
    bool dry_run = false; // V12: announce the plan, write NOTHING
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

    // V13-R1: path deps are consumed in place. The merge runs BEFORE the
    // channel contract is consulted: a path-only manifest has NO vcpkg-
    // channel deps (hermetic install answers "nothing to install" without
    // ever touching vcpkg), and the generated vcpkg.json never leaks a
    // path-dep name as a port name.
    auto merged = vr.manifest;
    const bool had_path_deps = std::any_of(
        vr.manifest.deps.begin(), vr.manifest.deps.end(),
        [](const auto& kv) { return kv.second.source_kind == "path"; });

    // V14-R6: when-block deps fold into the project-GLOBAL dep map here,
    // BEFORE any channel contract is consulted: the bypass check below sees
    // exactly what the build will resolve, and the generated wire names
    // exactly that. FIRST-WINS (merge_path_deps's law): the manifest's own
    // top-level declaration stands; a matching block only ADDS names the
    // project has not already constrained.
    merge_when_blocks(merged, current_platform_identity());

    // V14-R4: THE BYPASS LAW — a profile declaring "vcpkg_triplet": "none"
    // bypasses vcpkg; vcpkg-channel deps (string specs) have no resolver
    // under that law, so they die HERE, naming the field — before any
    // artifact is written (resolution dies first, the V14 law). Path/git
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
    // V21-R4: the transitive graph export — the merger's package edges,
    // keyed by cache name. The lock write attaches them to the git pins.
    std::map<std::string, std::vector<std::string>> graph;
    // V13-R3: registry deps forward FIRST — a vcpm-git one lowers to git-kind
    // (R2's clone/pin/lock/lowering machinery applies unchanged), a vcpkg-kind
    // one lowers to the vcpkg channel under its package name.
    if (!resolve_registry_deps(merged, manifest)) return 1;
    if (!resolve_git_deps(merged, manifest, root, lock_model, git_pins))
        return 1;
    // V25-R2: THE PREBUILT CHANNEL — fetched + verified + erased HERE,
    // BEFORE merge_path_deps (whose honest refusal would die on the kind).
    // V25-R5: the lock feeds the contradiction law; the verified pins
    // return through pins_out for the lock write.
    bool had_prebuilt_deps = false;
    std::map<std::string, vcpm::lockfile::prebuilt_pin> prebuilt_pins;
    if (!resolve_prebuilt_deps(merged.deps, deps_dir, had_prebuilt_deps,
                               &lock_model, &prebuilt_pins))
        return 1;
    if (!merge_path_deps(merged, manifest, nullptr, &lock_model, &git_pins,
                         current_platform_identity(), &graph))
        return 1;

    // V15-R5: THE INSTALL CONSUMPTION LAW — sdk-kind deps are erased from
    // the install map BEFORE the channel contract is consulted: the vendor
    // channel is not vcpkg's jurisdiction (the R3 channel-independence law,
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

    // V12: prefix staging — explicit intent only. The --prefix flag is
    // intent that MUST be answered honestly (no install block → error);
    // VCPM_PREFIX (V12-R2) is ambient staging intent: it upgrades a bare
    // install to staging ONLY when the manifest declares an install block —
    // an env var can never turn a successful deps-only contract into an
    // error (ledgered asymmetry).
    bool prefix_from_flag = !prefix.empty();
    if (prefix.empty()) {
        if (const char* env = std::getenv("VCPM_PREFIX"); env && *env)
            prefix = env;
    }
    // V16-R3: --destdir without a prefix stages nothing — the flag is intent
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
            // V16-R5 (drawn spec): $DESTDIR DEFAULTS --destdir — the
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
        // V13-R2/V25-R5: the lock is born from the git pins AND/OR the
        // verified prebuilt pins, and vcpkg never enters the picture
        // (hermetic-PATH law). A failed install never reaches here: no
        // phantom locks.
        if (!git_pins.empty() || !prebuilt_pins.empty()) {
            vcpm::lockfile::model lock;
            lock.git = git_pins;
            lock.prebuilt = prebuilt_pins;
            // V21-R4: the v2 edges — the transitive graph's demands ride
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

    // 1. The generated manifest: the only file vcpm authors for vcpkg.
    fs::create_directories(deps_dir, ec);
    if (ec) {
        std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                     deps_dir.string().c_str(), ec.message().c_str());
        return 1;
    }
    if (!write_generated_vcpkg_manifest(merged, deps_dir, lock_model.deps)) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                      (deps_dir / "vcpkg.json").string().c_str());
        return 1;
    }

    // 2. vcpkg install: cwd = .dependencies/, project-local binary cache.
    //    Real vcpkg REQUIRES the cache dir to exist (it exits 1 when
    //    VCPKG_DEFAULT_BINARY_CACHE names a missing path — probed 2026-12-11
    //    on vcpkg 2026-11-30). Create it here, not by luck.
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
    //     V8-R3: plugin sysdeps join the declared set — appended AFTER the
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

    // V14-R4: THE TRIPLET WIRE LAW — the profile's vcpkg_triplet names the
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
                const auto it = resolved.find(kv.first);
                if (it != resolved.end()) lock.deps[kv.first] = it->second;
            }
        }
        lock.git = git_pins;
        // V25-R5: the verified prebuilt pins ride the SAME lock (the
        // vcpkg + prebuilt mixed project's evidence, one document).
        lock.prebuilt = prebuilt_pins;
        // V21-R4: the v2 edges — the transitive graph's demands ride the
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
    // V23-R14: THE INSTALL-TIME GRAPH CACHE. depend-info resolves the
    // generated manifest's FULL transitive closure (manifest mode: cwd
    // .dependencies/, NO port args — probed 2026-12-17: per-port args die in
    // manifest mode; the bare `depend-info --format=json` resolves the
    // manifest's OWN graph). We normalize it into the cache the R12 gate +
    // R13 full-closure SBOM read: {"graphVersion":1,"packages":{name:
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
        // exactly as before R14 — the honor law never fabricates an edge).
    }
    std::printf("vcpm: installed deps for triplet %s\n", triplets[0].c_str());
    if (!git_pins.empty())
        std::printf("vcpm: installed %zu git dependenc%s\n", git_pins.size(),
                    git_pins.size() == 1 ? "y" : "ies");
    return 0;
}

// --- V12-R2: uninstall — the receipt is the contract --------------------------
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

// --- V6: doctor — the host-prerequisite report ------------------------------
//
// `vcpm doctor` answers "will this host build this manifest's dep graph?" without
// installing anything. It authors the same generated .dependencies/vcpkg.json
// install would (one channel, no drift), runs the dry-run oracle, resolves the
// graph to host capabilities, probes them, and prints the verdict. Exits nonzero
// when a prerequisite is missing, so CI can gate on it.

int cmd_doctor(int argc, char** argv) {
    std::string manifest;
    for (int i = 0; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (manifest.empty() && a != "--no-preflight") manifest = std::string(a);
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

    auto merged = vr.manifest;
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    // V24-R5: the config keys resolve NON-INTERACTIVELY (doctor reports; it
    // does not interact — the 3-arg resolve NEVER prompts, NEVER blocks). A
    // missing required key surfaces immediately (fail-fast visibility) and
    // folds into the final exit alongside the preflight report.
    const auto cfg = vcpm::config::resolve(
            vr.manifest.config, (fs::path(root_s) / ".vcpmrc").string(),
            env_get);
    for (const auto& e : cfg.errors)
        std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());

    // V10-R2: the lock is read through the SAME channel install reads it —
    // one reader, no drift. A corrupt vcpm.lock fails doctor at parse time,
    // before the dry-run oracle runs. V13-R2: the git channel resolves before
    // the merge, so doctor inspects the graph the build path would see.
    vcpm::lockfile::model lock_model;
    if (!read_lockfile(root, lock_model)) return 1;
    std::map<std::string, vcpm::lockfile::git_pin> git_pins;
    // V13-R3: registry deps forward FIRST — a vcpm-git one lowers to git-kind
    // (R2's clone/pin/lock/lowering machinery applies unchanged), a vcpkg-kind
    // one lowers to the vcpkg channel under its package name.
    if (!resolve_registry_deps(merged, manifest)) return 1;
    if (!resolve_git_deps(merged, manifest, root, lock_model, git_pins))
        return 1;

    // V13-R1: the same merge the build path runs — doctor inspects the
    // MERGED graph, so a path dep's vcpkg-channel deps are surfaced as host
    // prerequisites and no path-dep name leaks into the generated manifest.
    // V21-R2: the dep manifests' when-blocks fold under the same identity
    // the install path uses (one identity, every entry point).
    if (!merge_path_deps(merged, manifest, nullptr, &lock_model, &git_pins,
                         current_platform_identity(), nullptr))
        return 1;

    fs::create_directories(deps_dir, ec);
    if (!write_generated_vcpkg_manifest(merged, deps_dir, lock_model.deps)) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                      (deps_dir / "vcpkg.json").string().c_str());
        return 1;
    }

    // The dry-run oracle: cwd = .dependencies/, where the generated manifest
    // lives. This is the ONLY manifest-aware plan source (probed 2026-12-13:
    // --x-json does not exist for install; depend-info rejects per-port args in
    // manifest mode). A failing dry-run is an honest error, never a silent pass.
    const std::string cmd =
        "cd '" + deps_dir.string() + "' && vcpkg install --dry-run";
    const captured_run cap = capture(cmd);
    if (cap.code != 0) {
        // Surface the oracle's OWN words before our summary: vcpkg's complaint
        // is the diagnosis (e.g. the native client demands VCPKG_ROOT to find
        // the ports tree — probed 2026-12-13). Never swallow the why.
        if (!cap.out.empty()) std::fputs(cap.out.c_str(), stderr);
        std::fprintf(stderr,
                     "vcpm: error: the dry-run oracle failed (exit %d); cannot "
                     "inspect the host prerequisites\n",
                     cap.code);
        return 1;
    }
    const auto pm = vcpm::hostdeps::detect_package_manager();
    // V8-R3: plugin sysdeps join the declared set — appended AFTER the
    // manifest-declared ones, in plugin invocation order (target-name sorted).
    // preflight_from_plan dedupes first-source-wins: a capability shared with
    // the manifest appears exactly once, wherever it came from.
    std::vector<vcpm::hostdeps::sysdep> declared =
        merged.system_dependencies;
    const auto pr = resolve_plugins(merged, root_s, {});
    if (!pr.errors.empty()) {
        report_plugin_errors(manifest, pr.errors);
        return 1;
    }
    for (const auto& plan : pr.plans)
        for (const auto& cap : plan.system_dependencies)
            declared.push_back({cap, {}}); // capability form: empty packages
    const auto report = run_preflight_cached(cap.out, pm, declared);
    return (print_preflight(report, true) || !cfg.ok) ? 1 : 0;
}

// --- the build pipeline (shared by build/test/run) ----------------------------

int run_ninja(const std::string& root) {
    if (!have_command("ninja")) {
        std::fputs("vcpm: error: ninja not found on PATH\n", stderr);
        return 1;
    }
    const std::string cmd =
        "ninja -C '" + root + "' -f '" + g_build_prefix + "/build.ninja'";
    int status = std::system(cmd.c_str());
    if (status == -1) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

// Runs a manifest script from the project root; when `truncate_logs` is set,
// only the last 40 lines of combined output reach the user (AGENTS.md law).
int run_script(const std::string& root, const std::string& script,
               bool truncate_logs) {
    const std::string cmd = "cd '" + root + "' && " + script + " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) {
        std::fputs("vcpm: error: cannot run script\n", stderr);
        return 1;
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : 1;

    if (truncate_logs) {
        std::vector<std::string> lines;
        size_t start = 0;
        while (start <= out.size()) {
            size_t nl = out.find('\n', start);
            size_t end = (nl == std::string::npos) ? out.size() : nl;
            if (end > start || nl != std::string::npos)
                lines.push_back(out.substr(start, end - start));
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        // Drop a trailing empty line from the final newline, if present.
        if (!lines.empty() && lines.back().empty()) lines.pop_back();
        if (lines.size() > 40) {
            std::printf("... (truncated: showing last 40 of %zu lines) ...\n",
                        lines.size());
            for (size_t i = lines.size() - 40; i < lines.size(); ++i)
                std::printf("%s\n", lines[i].c_str());
        } else {
            for (const auto& line : lines) std::printf("%s\n", line.c_str());
        }
    } else {
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fflush(stdout);
    }
    return code;
}

// V9: {deps_inc}/{deps_lib} script substitution. The tokens expand to the
// RESOLVED dep flags (pkg-config --cflags/--libs, the V3 law) BEFORE sh ever
// sees the script. Order is dep-NAME sorted (the manifest model is a
// std::map — determinism is a law, not insertion order). No deps -> the tokens
// substitute to the empty string (they vanish, they do not linger). Unknown
// {tokens} pass through untouched: vcpm substitutes exactly two tokens, no
// magic. ONE LAW, EVERY ENTRY: every script invocation rides execute()'s
// script branch, so every entry point substitutes identically.
std::string expand_script_tokens(
    const std::string& script,
    const std::map<std::string, vcpm::ninja::external_dep_flags>& ext_deps) {
    if (script.find("{deps_") == std::string::npos) return script;
    std::string inc, lib;
    for (const auto& kv : ext_deps) { // map order: dep-name sorted
        const bool has_c = !kv.second.cflags.empty();
        const bool has_l = !kv.second.libs.empty();
        if (has_c) {
            if (!inc.empty()) inc += " ";
            inc += kv.second.cflags;
        }
        if (has_l) {
            if (!lib.empty()) lib += " ";
            lib += kv.second.libs;
        }
    }
    std::string out = script;
    out = vcpm::ninja::detail::replace_all(out, "{deps_inc}", inc);
    out = vcpm::ninja::detail::replace_all(out, "{deps_lib}", lib);
    return out;
}

// V7: `vcpm test` grew an argument. Three shapes, one verb:
// V14-R5: the host's own words (R1's law) — the triple the NATIVE path
// carries: probe_toolchain's compiler, asked for its -dumpmachine. "" =
// unprobeable, fail-closed: every axis build is then cross (honesty over
// hope — an unprovable native claim never runs binaries by default).
static std::string host_triple() {
    bool found = false;
    const auto tc = probe_toolchain(found);
    if (!found || tc.cxx.empty()) return "";
    std::string out;
    if (capture_cmd("'" + tc.cxx + "' -dumpmachine", out) != 0) return "";
    return trim(out);
}

//   vcpm test            → build all, run the "test" script (CLI contract)
//   vcpm test <file>     → <file> IS the manifest path (the V2 contract)
//   vcpm test <pattern>  → build all, then run ONLY the test binaries whose
//                          stem contains <pattern> (case-sensitive substring).
//                          Zero matches is an error, never a silent pass.
// Selection comes from the manifest model (the emitter's test_outputs), never
// from filename archaeology on disk: a stale .build/bin/test_ghost never runs.
int execute(int argc, char** argv, const char* script_name, bool truncate_logs,
            std::vector<std::string>* test_binaries = nullptr);

// --- The favoriteColor palette — the easter egg's product data -----------
//
// The Commander's ruling (2026-12-17) exempted favoriteColor from the
// sprawl law BY NAME; this table is its display-side vocabulary. Product
// DATA, not product knowledge: names map to ANSI SGR parameters (the basic
// 8 + 256-color extensions). THE LOOKUP LAW: case-insensitive; an unknown
// name resolves to NOTHING — the honest shrug, never a guess.
struct palette_entry {
    const char* name;
    const char* sgr; // the SGR parameter string ("31", "38;5;208", ...)
};

static const palette_entry k_palette[] = {
    {"black", "30"},           {"red", "31"},
    {"green", "32"},           {"yellow", "33"},
    {"blue", "34"},            {"magenta", "35"},
    {"cyan", "36"},            {"white", "37"},
    {"orange", "38;5;208"},    {"purple", "38;5;129"},
    {"pink", "38;5;218"},      {"gold", "38;5;220"},
    {"silver", "38;5;250"},    {"teal", "38;5;30"},
    {"chartreuse", "38;5;118"}, {"crimson", "38;5;161"},
};

// Case-insensitive palette lookup. Returns the entry (a pointer INTO the
// array — callers compare with `==` for the spotlight) or nullptr.
static const palette_entry* resolve_palette_entry(const std::string& name) {
    std::string lower;
    lower.reserve(name.size());
    for (char c : name)
        lower +=
            static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const auto& e : k_palette)
        if (lower == e.name) return &e;
    return nullptr;
}

// The manifest's favorite color, read from cwd's vcpm.json (read-only,
// cheap; the build pipeline has already proved it parses — a parse failure
// here is impossible by construction, and the plain lanes ride anyway).
// Empty = undeclared or unreadable: every caller treats empty as "no egg".
static std::string cwd_favorite_color() {
    std::ifstream in("vcpm.json", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    if (text.empty()) return std::string();
    auto vr = vcpm::manifest::validate(text, "vcpm.json");
    return vr.ok ? vr.manifest.favorite_color : std::string();
}

// `vcpm colors` — the hidden verb (the easter egg's second use; the
// documentation keeps its question marks ON PURPOSE, the Commander's order).
// THE TOTALITY LAW: this verb never dies on a missing favorite — no
// manifest, no color, unknown color: the palette prints, the honest note
// rides, the rainbow is complete without you. An explicit path naming a
// missing file IS an honest death (the explicit demand is honored or it
// dies — the house law). Hidden: never rides usage() (the egg stays an
// egg until someone goes looking).
int cmd_colors(int argc, char** argv) {
    std::string manifest_path = "vcpm.json";
    const bool explicit_path = argc >= 1;
    if (explicit_path) manifest_path = argv[0];
    std::error_code ec;
    if (explicit_path && !fs::is_regular_file(manifest_path, ec)) {
        std::fprintf(stderr, "vcpm: error: no vcpm.json at %s\n",
                     manifest_path.c_str());
        return 1;
    }
    std::ifstream in(manifest_path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    bool have_manifest = false;
    std::string favorite;
    if (!text.empty()) {
        auto vr = vcpm::manifest::validate(text, manifest_path.c_str());
        if (vr.ok) {
            have_manifest = true;
            favorite = vr.manifest.favorite_color;
        }
    }
    const palette_entry* fav =
        favorite.empty() ? nullptr : resolve_palette_entry(favorite);
    std::printf("vcpm colors -- the known palette:\n");
    for (const auto& e : k_palette) {
        std::printf("  %-12s \x1b[%sm", e.name, e.sgr);
        // The swatch: six UTF-8 blocks, hex-escaped (no locale surprises).
        std::printf("\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88"
                    "\xe2\x96\x88\xe2\x96\x88\x1b[0m");
        if (fav == &e) std::printf("  <-- this project's favorite");
        std::printf("\n");
    }
    if (!have_manifest || favorite.empty()) {
        std::printf("vcpm: no favorite color declared -- the rainbow is "
                    "complete without you\n");
    } else if (!fav) {
        std::printf("vcpm: favorite color \"%s\" is not in the known "
                    "palette -- the rainbow shrugs\n",
                    favorite.c_str());
    }
    return 0;
}

int cmd_test(int argc, char** argv) {
    // V14-R5: the axis is stripped FIRST — the same law execute/install/
    // compdb ride. The pattern path's execute(0, nullptr, ...) call used to
    // be flag-blind: --target died there as "no test binaries match".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    if (args.empty()) return execute(0, argv, "test", true); // bare: script path
    std::error_code ec;
    if (fs::is_regular_file(args[0], ec)) {
        // A file argument = manifest path: forward the STRIPPED args (execute
        // re-resolves — idempotent: the flag is gone, the env form is stable).
        std::vector<char*> cargv;
        cargv.reserve(args.size());
        for (auto& s : args) cargv.push_back(const_cast<char*>(s.c_str()));
        return execute(static_cast<int>(cargv.size()), cargv.data(), "test",
                       true);
    }
    // Pattern path: the manifest is vcpm.json in the cwd; build everything
    // (incremental, cheap via ninja), then run only the declared test binaries
    // whose stem matches the pattern. Each binary's output rides the same
    // tail-40 discipline the script path uses.
    std::vector<std::string> test_outputs;
    const int rc = execute(0, nullptr, nullptr, false, &test_outputs);
    if (rc != 0) return rc;
    const std::string pattern = args[0];
    // V14-R5: THE EMULATOR LAW + THE SKIP LAW. The profile's word is the
    // law: a declared "emulator" routes every matched binary through it
    // (the emulator string is shell — its arguments ride word-split, the
    // same truth every vcpm script rides); a CROSS target (the profile's
    // triple ≠ the host's own words) with NO emulator cannot run on the
    // host and reports the skip cleanly — the build already happened
    // (execute above ran ninja); selection is moot when nothing may run.
    std::string launch;
    if (g_target_axis && !g_target.emulator.empty())
        launch = g_target.emulator + " ";
    else if (g_target_axis && g_target.triple != host_triple()) {
        std::printf("vcpm: [SKIPPED: cross-target without emulator]\n");
        return 0;
    }
    std::vector<std::string> matched;
    for (const auto& out : test_outputs)
        if (fs::path(out).stem().string().find(pattern) != std::string::npos)
            matched.push_back(out);
    if (matched.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: no test binaries match \"%s\" (the manifest "
                     "declares %zu test binary(ies); selection is manifest-"
                     "driven, never filename archaeology)\n",
                     pattern.c_str(), test_outputs.size());
        return 1;
    }
    std::sort(matched.begin(), matched.end());
    int failures = 0;
    for (const auto& bin : matched)
        if (run_script(".", launch + bin, true) != 0) ++failures;
    if (failures != 0) {
        std::fprintf(stderr, "vcpm: error: %zu of %zu test binaries failed\n",
                     static_cast<size_t>(failures), matched.size());
        return 1;
    }
    // THE VICTORY LAP — the easter egg's first use (?). The success
    // line announces the aggregation; on a real TTY it wears the project's
    // favorite color. THE TTY GATE LAW: piped output NEVER carries escape
    // bytes (the ladder rides pipes; byte-identity is sacred). No favorite,
    // no palette match, or no TTY: the plain line rides anyway — the
    // victory lap is a FEATURE, not an egg-only line.
    const std::string victory =
        "vcpm: " + std::to_string(matched.size()) + " test " +
        (matched.size() == 1 ? "binary" : "binaries") + " passed";
    const std::string favorite = cwd_favorite_color();
    const palette_entry* fav =
        favorite.empty() ? nullptr : resolve_palette_entry(favorite);
    if (fav && ::isatty(::fileno(stdout)) != 0)
        std::printf("\x1b[%sm%s\x1b[0m\n", fav->sgr, victory.c_str());
    else
        std::printf("%s\n", victory.c_str());
    return 0;
}

// The pipeline: read → validate → deps guard → probe → emit → write → ninja
// → (optional) script. Returns the process exit code. `test_binaries`, when
// non-null, receives the root-relative test binary paths the plan produced
// (V7: the manifest model, not the disk, is the source of test selection).
// --- V11: the front half of the build pipeline ------------------------------
//
// ONE LAW, EVERY ENTRY: `vcpm build/test/run` and `vcpm compdb` share one
// generation path — read → validate → deps guard → toolchain probe → plugins
// → emit → write build.ninja → birth the compile DB. The build graph and the
// LSP database are the same graph seen twice; they cannot diverge.

struct project_generation {
    bool ok = false;
    std::string root_s;
    vcpm::manifest::model manifest;
    std::map<std::string, vcpm::ninja::external_dep_flags> ext_deps;
    std::vector<std::string> test_outputs;
    bool db_ok = false;    // V11: did .build/compile_commands.json get born?
    size_t db_entries = 0; // V11: how many compile commands it holds
};

// Births .build/compile_commands.json from the graph (V11): queries ninja's
// own compdb over the freshly written build file, normalizes, writes. The DB
// is born BEFORE ninja runs — even a build that fails to compile births it
// (it is a graph query, not a compile product). Best-effort by contract:
// failure warns honestly, never fails the build over a derived artifact.
// V22: the query asks for BOTH compile rules — cxx (C++) and cc (the C
// channel); an LSP that sees only one channel sees half the project.
bool birth_compile_db(const std::string& root_s, size_t& entries) {
    const std::string cmd =
        "ninja -C '" + root_s + "' -f '" + g_build_prefix +
        "/build.ninja' -t compdb cxx cc";
    const auto rr = vcpm::compdb::render(capture_stdout(cmd));
    if (!rr.ok) {
        std::fprintf(stderr, "vcpm: warning: compile DB not born (%s)\n",
                     rr.error.c_str());
        return false;
    }
    const fs::path db =
        fs::path(root_s) / g_build_prefix / "compile_commands.json";
    std::ofstream out(db, std::ios::binary | std::ios::trunc);
    out << rr.text;
    out.close();
    if (!out) {
        std::fprintf(stderr, "vcpm: warning: cannot write %s\n",
                     db.string().c_str());
        return false;
    }
    entries = rr.entries;
    return true;
}

// --- V15: configure probes — the measurement, not the gate -------------------
//
// A top-level "probes" block declares compile-time feature measurements. Each
// check runs against the ACTIVE toolchain (the V14 axis profile when live —
// never blindly the host): the cxx that compiles the project's targets. The
// measurement TU is deliberately minimal — active cxx + the project's std
// translation (the SAME translator the emitter uses: semantics in, flags out).
// No project defines, no arch flags: a probe measures the toolchain's default
// environment plus the std the manifest declares. A check that needs more is
// a future failing test's job, not this rung's.
//
// The hasSymbol oracle is a CALL, not an address-of: `extern "C" int <sym>(...)`
// followed by `<sym>()` — an address comparison folds away under -O3 (the
// R7 lying-oracle lesson, one octave up); a call to an external function
// cannot be elided, and the linker resolves by NAME, so the verdict is honest
// for function and data symbols alike.
//
// The verdicts land in <build_dir>/generated/<header> as deterministic
// "#define <NAME> 1" / "/* #undef <NAME> */" lines, written ONLY when the
// bytes differ: an unchanged tree never touches the mtime, so ninja rebuilds
// nothing (the 0ms-rebuild law, earned without a cache file). The generated
// dir rides every BUILT-IN app/lib/test target's include path (the defines
// precedent: custom and plugin edges never see it — structural exclusion).

// One measurement TU, one compile/link measurement. The verdict: true = the
// probe PASSED (the macro defines), false = it failed (undef). A failed
// measurement is a VERDICT, never a build death.
static bool run_probe_check(const std::string& cxx_cmd,
                            const vcpm::manifest::probe_check& pc,
                            const fs::path& tu_path) {
    std::string tu;
    for (const auto& h : pc.headers) tu += "#include <" + h + ">\n";
    if (!pc.has_header.empty()) {
        tu += "#include <" + pc.has_header + ">\n";
    } else if (!pc.has_symbol.empty()) {
        // hasSymbol: declared extern "C" (the probe's documented semantics —
        // the wire names a symbol, the measurement reaches it as a C symbol)
        // and CALLED: the call survives every optimization level.
        tu += "extern \"C\" int " + pc.has_symbol + "(...);\n";
        tu += "int main() { return " + pc.has_symbol + "(); }\n";
    } else {
        tu += pc.compiles + "\n";
    }
    {
        std::ofstream out(tu_path, std::ios::binary);
        out << tu;
    }
    // hasHeader/compiles: -fsyntax-only — compilation IS the measurement.
    // hasSymbol: full compile+link to a throwaway binary — the LINK is the
    // measurement (default link flags: libc + the toolchain's own defaults).
    std::string cmd = cxx_cmd;
    const bool link_step = !pc.has_symbol.empty();
    if (link_step)
        cmd += " -o '" + (tu_path.parent_path() / "vcpm-probe-bin").string() + "'";
    else
        cmd += " -fsyntax-only";
    cmd += " '" + tu_path.string() + "'";
    std::string out_txt;
    const int rc = capture_cmd(cmd, out_txt);
    std::error_code ec;
    fs::remove(tu_path, ec);
    if (link_step) fs::remove(tu_path.parent_path() / "vcpm-probe-bin", ec);
    return rc == 0;
}

// Runs the whole probe block: measures every check against the ACTIVE
// toolchain, records the verdicts in the generated header, and wires
// <build_dir>/generated into every built-in app/lib/test target. Returns
// false ONLY on an infrastructure death (unwritable header) — a failed
// measurement is a verdict, never a death.
static bool run_configure_probes(vcpm::manifest::model& m,
                                 const vcpm::ninja::toolchain& tc,
                                 const std::string& root_s) {
    const std::string gen_rel = g_build_prefix + "/generated";
    // 1. MEASURE — declaration order, one TU per check, active toolchain.
    const std::string cxx_cmd =
        "'" + tc.cxx + "' " + vcpm::ninja::detail::std_flag(m, tc);
    const fs::path tmp_base = fs::temp_directory_path();
    std::vector<std::string> verdicts;
    for (size_t i = 0; i < m.probes.checks.size(); ++i) {
        const auto& pc = m.probes.checks[i];
        const fs::path tu =
            tmp_base / ("vcpm-probe-" + std::to_string(::getpid()) + "-" +
                        std::to_string(i) + ".cpp");
        const bool passed = run_probe_check(cxx_cmd, pc, tu);
        if (passed)
            verdicts.push_back("#define " + pc.define + " 1");
        else
            verdicts.push_back("/* #undef " + pc.define + " */");
    }
    // 2. RECORD — deterministic header: guard derived from the name, verdicts
    //    in declaration order, NO timestamp (byte-stability is the law: an
    //    unchanged tree must not touch the mtime).
    std::string base = m.probes.header;
    const auto slash = base.find_last_of('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    std::string guard;
    for (char c : base)
        guard +=
            (std::isalnum(static_cast<unsigned char>(c))
                 ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                 : '_');
    std::string body;
    body += "// Generated by vcpm — configure probe verdicts. Do not edit:\n";
    body += "// every line is MEASURED against the active toolchain, not assumed.\n";
    body += "#ifndef " + guard + "\n#define " + guard + "\n";
    for (const auto& v : verdicts) body += v + "\n";
    body += "#endif // " + guard + "\n";
    // 3. WRITE IFF DIFFERENT — the 0ms-rebuild law.
    const fs::path hdr = fs::path(root_s) / gen_rel / m.probes.header;
    std::string existing;
    {
        std::ifstream in(hdr, std::ios::binary);
        existing.assign((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
    }
    if (existing != body) {
        std::error_code ec;
        fs::create_directories(hdr.parent_path(), ec);
        std::ofstream out(hdr, std::ios::binary);
        if (!out) {
            std::fprintf(stderr,
                         "vcpm: error: cannot write generated header: %s\n",
                         hdr.string().c_str());
            return false;
        }
        out << body;
    }
    // 4. WIRE — the generated dir rides every BUILT-IN app/lib/test target's
    //    include path. Custom and plugin edges never see it: structural
    //    exclusion (the defines precedent), not policed. The compile DB is
    //    derived from the ninja graph, so it inherits the wiring for free.
    for (auto& t : m.targets) {
        if (vcpm::manifest::detail::is_target_type(t.type) && t.type != "custom")
            t.include_dirs.push_back(gen_rel);
    }
    return true;
}

// --- V22-R6: the export maps ------------------------------------------------
//
// For every shared-lib target that declares "exports", write the
// platform-native export map under <build_dir>/exports/<target>.<ext>.
// The bytes derive from the SAME allowlist the emitter wires onto the
// solink edge (ninja.hpp's detail::export_map_ext / export_map_flag —
// one table, two callers): a GNU version script on ELF/GCC/Clang, a
// Mach-O exported-symbols list on Apple, a module-definition file on
// MSVC. The emitter owns the FLAG; this function owns the BYTES.
//
// WRITE IFF DIFFERENT — the 0ms-rebuild law (V15-R1): unchanged bytes
// never touch the mtime, so the order-only solink edge never fires a
// pointless relink. Static libs are structurally inert (no file, no
// flag — the systemLibs precedent): the allowlist is accepted at parse,
// but no solink edge exists to consume it.

static bool write_export_maps(const vcpm::manifest::model& m,
                              const vcpm::ninja::toolchain& tc,
                              const std::string& root_s,
                              const std::string& triple) {
    for (const auto& tgt : m.targets) {
        if (tgt.type != "lib" || tgt.linkage != "shared" ||
            tgt.exports.empty())
            continue;
        // sorted + deduped — the determinism law (two runs, same bytes)
        std::vector<std::string> syms(tgt.exports);
        std::sort(syms.begin(), syms.end());
        syms.erase(std::unique(syms.begin(), syms.end()), syms.end());
        const std::string ext =
            vcpm::ninja::detail::export_map_ext(tc, triple);
        std::string body;
        if (ext == ".def") {
            // MSVC module definition: EXPORTS, one symbol per line
            body = "EXPORTS\n";
            for (const auto& s : syms) body += "  " + s + "\n";
        } else if (ext == ".exp") {
            // Apple exported-symbols list: one symbol per line, with the
            // Mach-O leading-underscore convention
            for (const auto& s : syms) body += "_" + s + "\n";
        } else {
            // GNU version script: the global: allowlist; local: *;
            // demotes everything else to local visibility — the leak
            // class (internal helpers, --whole-archive stubs) dies here
            body = "{\n  global:\n";
            for (const auto& s : syms) body += "    " + s + ";\n";
            body += "  local:\n    *;\n};\n";
        }
        const fs::path path =
            fs::path(root_s) / g_build_prefix / "exports" / (tgt.name + ext);
        std::string existing;
        {
            std::ifstream in(path, std::ios::binary);
            existing.assign((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
        }
        if (existing != body) {
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            std::ofstream out(path, std::ios::binary);
            if (!out) {
                std::fprintf(stderr,
                             "vcpm: error: cannot write export map: %s\n",
                             path.string().c_str());
                return false;
            }
            out << body;
        }
    }
    return true;
}

project_generation generate_project(const std::string& manifest) {
    project_generation g;
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return g;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) {
        print_diagnostics(manifest, vr.errors);
        return g;
    }
    g.manifest = vr.manifest;

    // V17-R4: the profile RELOCATES the tree — .build/<profile> native,
    // .build/<triple>/<profile> under the axis. ABSENT profile = today's
    // .build unchanged (every existing path oracle untouched). Every
    // consumer of g_build_prefix (the emitter, run_ninja, the DB birth,
    // compdb --link, the run binary) reads the global AFTER this point —
    // generate_project is the single gate every verb passes through.
    if (!g.manifest.profile.empty()) {
        g_build_prefix = g_target_axis
                             ? ".build/" + g_target.triple + "/" +
                                   g.manifest.profile
                             : ".build/" + g.manifest.profile;
    }

    const fs::path root = fs::path(manifest).parent_path();
    g.root_s = root.empty() ? std::string(".") : root.string();

    // V13-R2: the lock is read through the SAME channel install reads it (a
    // corrupt vcpm.lock fails the build at parse time — fail fast), and the
    // git channel resolves BEFORE the merge rewrites git-kind entries to
    // path-kind. The dead-rev test pins this: `vcpm build` dies naming the
    // pin, exactly like install.
    vcpm::lockfile::model lock_model;
    if (!read_lockfile(g.root_s, lock_model)) return g;
    std::map<std::string, vcpm::lockfile::git_pin> git_pins;
    // V13-R3: registry deps forward FIRST (the install path's law).
    if (!resolve_registry_deps(g.manifest, manifest)) return g;
    if (!resolve_git_deps(g.manifest, manifest, g.root_s, lock_model,
                          git_pins))
        return g;

    // V13-R1: path deps are consumed in place — the merge happens at the
    // MODEL level, before anything consumes m.deps or m.targets: dep lib
    // targets lower into the graph, ambient lib names inject into every
    // app/test target's deps, and the dep's vcpkg-channel deps join the
    // root's map (first-wins). After the merge, m.deps holds only
    // vcpkg-channel truth — the guard below sees exactly that. V18-R1: the
    // CMake bridge writes its resolved flags straight into g.ext_deps —
    // the same map the vcpkg channel fills, the same emitter law consumes.
    if (!merge_path_deps(g.manifest, manifest, &g.ext_deps, &lock_model,
                         &git_pins, current_platform_identity(), nullptr))
        return g;

    bool found = false;
    vcpm::ninja::toolchain tc = probe_toolchain(found);
    if (!found) {
        std::fputs("vcpm: error: no C++ compiler found (tried g++, clang++)\n",
                   stderr);
        return g;
    }

    // V14-R3: THE HOST/TARGET SPLIT — with the axis live, the emitter's
    // toolchain IS the profile's: the declared cxx/cc run every app/lib/test
    // edge, the declared ar archives, and the profile's cflags/ldflags ride
    // those command lines (appended last — the documented order law). A
    // profile naming only cc borrows it as cxx (the schema demands >=1
    // compiler); an unnamed ar falls back to the host's (GNU ar is
    // architecture-blind — a documented fallback, not a hope).
    if (g_target_axis) {
        vcpm::ninja::toolchain cross;
        cross.family = vcpm::toolchains::infer_family(g_target.cc,
                                                      g_target.cxx);
        cross.cxx = g_target.cxx.empty() ? g_target.cc : g_target.cxx;
        // V22: the C channel — .c rides the profile's cc; a profile naming
        // only cxx borrows it (the documented fallback), a cc-only profile
        // already made cxx = cc (the schema demands >=1 compiler, R14-R3).
        cross.cc = g_target.cc.empty() ? cross.cxx : g_target.cc;
        cross.ar = g_target.ar.empty() ? tc.ar : g_target.ar;
        cross.cflags = g_target.cflags;
        cross.ldflags = g_target.ldflags;
        tc = cross;
    }

    // V17-R1: THE SANITIZER RIDE — --sanitize rides compile AND link edges
    // (ASan/UBSan/TSan need the flag at BOTH stages: the runtime ships with
    // the link). SEMANTICS IN, FLAGS OUT: the CLI's words (asan|ubsan|tsan,
    // validated at strip time) translate to the PROBED toolchain's OWN
    // vocabulary — GCC knows address/undefined/thread, clang knows both
    // spellings. One flag, both edges.
    if (!g_sanitize.empty()) {
        std::string translated;
        size_t pos = 0;
        while (pos <= g_sanitize.size()) {
            const size_t comma = g_sanitize.find(',', pos);
            const std::string member =
                g_sanitize.substr(pos, comma == std::string::npos
                                          ? std::string::npos
                                          : comma - pos);
            if (!translated.empty()) translated += ",";
            if (tc.family == "gcc") {
                if (member == "asan") translated += "address";
                else if (member == "ubsan") translated += "undefined";
                else if (member == "tsan") translated += "thread";
                else translated += member; // strip-validated: unreachable
            } else {
                translated += member;
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        const std::string flag = "-fsanitize=" + translated;
        tc.cflags.push_back(flag);
        tc.ldflags.push_back(flag);
    }

    // V17-R6: --lto and --coverage ride compile AND link edges (the
    // --sanitize template): -flto needs the flag at BOTH stages (the IR
    // compiles in, the LTO link resolves it); --coverage likewise (.gcno at
    // compile, the gcov runtime records at run). gcc/clang vocabulary — the
    // msvc branches (/LTCG; coverage has no msvc shape) are a ledgered gap.
    if (g_lto) {
        tc.cflags.push_back("-flto");
        tc.ldflags.push_back("-flto");
    }
    if (g_coverage) {
        tc.cflags.push_back("--coverage");
        tc.ldflags.push_back("--coverage");
    }

    // V16-R2: the packager environment rides LAST — after the axis fold: an
    // opted-in distro's words override even the declared cross profile. No
    // opt-in, no effect (apply_distro_env returns instantly; the switch is
    // the flag's, not the environment's).
    apply_distro_env(tc);

    // V14: the platform axis — probe the target platform, then fold every
    // matching "when" block into its target at the MODEL level. One pass,
    // every target — including the path-dep libs merged in above (one law,
    // every target). Native (no --target): the host's own words, R1's law.
    // With the target axis live: the resolved profile IS the identity (R2).
    // V14-R6: this merge PRECEDES the deps guard below — a matching block's
    // deps join m.deps here, and the guard resolves them through pkg-config
    // like any other vcpkg-channel dep. Resolution dies before artifacts.
    merge_when_blocks(g.manifest,
                      g_target_axis ? target_platform_identity(tc)
                                    : probe_platform(tc));

    // V15-R3: the vendor SDK channel resolves HERE — after the when-block
    // fold (a matching block's "sdk" deps join the map above, and this
    // resolves exactly what the build will bind) and BEFORE the vcpkg deps
    // guard (an SDK-only project's map is now empty: channel independence
    // — no pkg-config demand, no .dependencies/ requirement). The
    // consumption law erased the sdk-kind entries; the resolved flags ride
    // the same ext_deps map the vcpkg channel fills.
    // V25-R4: the gate opens for the prebuilt kind too — a prebuilt-only
    // project MUST reach the vendor lane (the deps guard would otherwise
    // treat a prebuilt dep as a vcpkg-channel port and die at pkg-config:
    // a ninja mystery the lane exists to prevent).
    const bool has_prebuilt_deps = std::any_of(
        g.manifest.deps.begin(), g.manifest.deps.end(),
        [](const auto& kv) { return kv.second.source_kind == "prebuilt"; });
    if ((!g.manifest.sdks.empty() || has_prebuilt_deps) &&
        !resolve_sdk_deps(g.manifest, g.ext_deps, g.root_s))
        return g;

    // The deps guard (V3): top-level deps are the vcpkg channel. Pre-install
    // -> honest pointer, not a mystery. Post-install -> every dep resolved
    // through pkg-config; the flags ride into the emitter verbatim. V14-R6:
    // the map now holds the when-block merge too — same channel, same law.
    if (!g.manifest.deps.empty() &&
        !resolve_external_deps(manifest, g.root_s, g.manifest.deps,
                               g.ext_deps))
        return g;

    // V15: configure probes — measure against the ACTIVE toolchain, record
    // the verdicts, wire the generated dir into the built-in targets. A
    // failed measurement is a verdict; only an infrastructure death
    // (unwritable header) stops the build here.
    if (g.manifest.has_probes &&
        !run_configure_probes(g.manifest, tc, g.root_s))
        return g;

    // V8: plugin orchestration — the shared resolve_plugins() (see above):
    // resolve bound plugins, invoke one-per-plugin-type-target (target-name
    // sorted — determinism is a law), validate every response. The required
    // tools probe is a BUILD-PATH gate only (R3 scope discipline): probed
    // BEFORE ninja runs, so a missing tool is an honest diagnostic, not a
    // mid-build failure.
    auto pr = resolve_plugins(g.manifest, g.root_s, g.ext_deps);
    for (const auto& plan : pr.plans) {
        for (const auto& tool : plan.required_tools) {
            if (vcpm::plugins::find_on_path(tool).empty()) {
                pr.errors.push_back("plugin \"" + plan.plugin_name +
                                    "\" (target \"" + plan.target_name +
                                    "\") requires tool \"" + tool +
                                    "\", which is not on PATH");
            }
        }
    }
    report_plugin_errors(manifest, pr.errors);
    if (!pr.errors.empty()) return g;

    // V19-R2: THE NASM CHANNEL'S PROBE GATE + FORMAT INFERENCE. Any .asm
    // source demands nasm on PATH (the probe law — have_command decides;
    // absent dies honestly naming the tool). The object format infers from
    // the ACTIVE triple (the axis profile when live, the host's
    // -dumpmachine otherwise); the per-target "nasmFormat" override wins in
    // the emitter (the inferred format is the fallback — an empty inference
    // with no override dies there, naming both escape hatches).
    std::string nasm_format;
    bool has_asm_src = false;
    for (const auto& tgt : g.manifest.targets) {
        for (const auto& pattern : tgt.src) {
            for (const auto& f :
                 vcpm::glob::glob_expand(fs::path(g.root_s), pattern)) {
                if (fs::path(f).extension() == ".asm") {
                    has_asm_src = true;
                    break;
                }
            }
            if (has_asm_src) break;
        }
        if (has_asm_src) break;
    }
    if (has_asm_src) {
        if (!have_command("nasm")) {
            std::fputs("vcpm: error: the .asm channel requires nasm on PATH"
                       " (install it, or use .s/.S sources)\n",
                       stderr);
            return g;
        }
        const std::string triple =
            g_target_axis ? g_target.triple
                          : current_platform_identity().triple;
        nasm_format = infer_nasm_format(triple);
    }

    // V22-R6: THE EXPORT MAPS — written BEFORE emit: the solink edge
    // references their paths, and the content-diff write preserves the
    // mtime across no-op rebuilds (the 0ms law). The ACTIVE triple picks
    // the map's shape (msvc .def / apple .exp / everything else .ver —
    // the same discriminator the emitter's flag translation reads).
    const std::string active_triple =
        g_target_axis ? g_target.triple : current_platform_identity().triple;
    if (!write_export_maps(g.manifest, tc, g.root_s, active_triple))
        return g;

    const auto emitted =
        vcpm::ninja::emit(g.manifest, tc, fs::path(g.root_s), g.ext_deps,
                          manifest, pr.plans, g_build_prefix, nasm_format,
                          active_triple);
    if (!emitted.ok) {
        for (const auto& e : emitted.errors)
            std::fprintf(stderr, "%s: error: %s\n", manifest.c_str(), e.c_str());
        return g;
    }

    fs::create_directories(fs::path(g.root_s) / g_build_prefix);
    {
        std::ofstream out(fs::path(g.root_s) / g_build_prefix / "build.ninja",
                          std::ios::binary | std::ios::trunc);
        out << emitted.text;
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         (fs::path(g.root_s) / g_build_prefix / "build.ninja")
                             .c_str());
            return g;
        }
    }

    g.db_ok = birth_compile_db(g.root_s, g.db_entries);
    g.test_outputs = emitted.test_outputs;
    g.ok = true;
    return g;
}

// --- V12: prefix staging — the product's journey from .build/bin to the prefix
//
// ONE LAW, EVERY ENTRY extends here: the staging source is ALWAYS the build
// graph's product (.build/bin), never a recompile. Copy, don't rebuild: what
// you test is what you ship, byte for byte — the receipt proves it with
// SHA-256. The sacred law holds: staging writes ONLY under <prefix>, never
// the source tree, never .git.
namespace {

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

} // namespace

// V15-R2: the .pc content for an installed lib target. Deterministic bytes
// (no timestamp — the byte-stability law the receipt inherits). ${prefix}
// stays UNEXPANDED in the file: pkg-config expands it at query time, so the
// .pc relocates with the prefix tree. The shape is the ecosystem contract:
// Cflags points at the lib's staged public-header namespace
// (<prefix>/include/<name>/ — V12's consumable layout), Libs at the staged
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
    // V16-R3: THE DESTDIR LAW — the binary package's fakeroot: staged files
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
                tgt->type == "app" ? ""
                : (tgt->linkage == "shared" ? ".so" : ".a");
            const std::string rel =
                tgt->type == "app"
                    ? "bin/" + name
                    : "lib/lib" + name + ext;
            std::printf("  %s  (%s target)\n", rel.c_str(),
                        tgt->type.c_str());
            if (tgt->type == "lib") {
                for (const auto& inc : tgt->public_include_dirs)
                    std::printf("  include/%s/  <- %s  (public headers)\n",
                                name.c_str(), inc.c_str());
                std::printf("  lib/pkgconfig/%s.pc  (pkg-config export)\n",
                            name.c_str());
            }
        }
        for (const auto& asset : m.install_assets) {
            for (const auto& match :
                 vcpm::glob::glob_expand(fs::path(root_s), asset.from)) {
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
                : (tgt->linkage == "shared" ? ".so" : ".a");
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
    for (const auto& asset : m.install_assets) {
        for (const auto& match :
             vcpm::glob::glob_expand(fs::path(root_s), asset.from)) {
            planned[asset.to + "/" + asset_rel(asset.from, match)] =
                fs::path(root_s) / match;
            is_app[asset.to + "/" + asset_rel(asset.from, match)] = false;
        }
    }

    // Copy every planned file into place; hash the bytes actually staged.
    nlohmann::json files = nlohmann::json::object();
    for (const auto& [rel, src] : planned) {
        const fs::path dst = staging_root / rel;
        std::error_code ec;
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            std::fprintf(stderr, "vcpm: error: cannot stage %s -> %s: %s\n",
                         src.string().c_str(), dst.string().c_str(),
                         ec.message().c_str());
            return 1;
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
        // Hash what is actually on disk: the receipt's truth is the product's
        // truth, not the source's claim about it.
        std::ifstream in(dst, std::ios::binary);
        std::ostringstream bytes;
        bytes << in.rdbuf();
        files[rel] = vcpm::sha256::hex(bytes.str());
    }

    // V15-R2: the pkg-config export — every installed LIB target gets
    // <prefix>/lib/pkgconfig/<name>.pc: the ecosystem contract that lets a
    // NON-vcpm consumer compile+link against the staged library. Apps get
    // none: pkg-config is the library contract, not the app one. The .pc is
    // receipted below like every staged file (V12 law — which is also why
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

// V17-R6: THE LINT PASS — --lint runs clang-tidy on the compiled sources.
// Probe-gated (the probe law: have_command decides — absent clang-tidy dies
// honestly naming the tool). The default check set catches real bugs
// (clang-analyzer + bugprone; style silenced by the leading -*). Warnings
// are REPORTED, not fatal — clang-tidy's own exit law (warnings exit 0
// unless --warnings-as-errors). The output rides stdout (the log).
static int run_lint_pass(const project_generation& g) {
    if (!have_command("clang-tidy")) {
        std::fputs("vcpm: error: --lint requires clang-tidy on PATH "
                   "(install it, or drop --lint)\n",
                   stderr);
        return 1;
    }
    const std::string std_arg = g.manifest.std_value.empty()
                                    ? std::string()
                                    : " -std=" + g.manifest.std_value;
    for (const auto& tgt : g.manifest.targets) {
        if (tgt.type == "custom" || tgt.src.empty()) continue;
        std::vector<std::string> sources;
        for (const auto& pattern : tgt.src) {
            auto found = vcpm::glob::glob_expand(fs::path(g.root_s), pattern);
            sources.insert(sources.end(), found.begin(), found.end());
        }
        if (sources.empty()) continue;
        std::sort(sources.begin(), sources.end());
        sources.erase(std::unique(sources.begin(), sources.end()),
                      sources.end());
        std::string cmd = "cd '" + g.root_s + "' && clang-tidy "
                          "-checks='-*,clang-analyzer-*,bugprone-*'";
        for (const auto& s : sources) cmd += " '" + s + "'";
        if (!std_arg.empty()) cmd += " --" + std_arg;
        std::string out;
        capture_cmd(cmd, out); // the exit is IGNORED: warnings are not fatal
        if (!out.empty()) std::fputs(out.c_str(), stdout);
    }
    return 0;
}

int execute(int argc, char** argv, const char* script_name, bool truncate_logs,
            std::vector<std::string>* test_binaries) {
    // V14-R2: the target axis is stripped BEFORE anything interprets argv —
    // execute's argv[0]=manifest convention must never see --target.
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    const std::string manifest = args.empty() ? "vcpm.json" : args[0];
    const auto g = generate_project(manifest);
    if (!g.ok) return 1;
    if (test_binaries) *test_binaries = g.test_outputs;

    const int rc = run_ninja(g.root_s);
    if (rc != 0) return rc;

    // V17-R6: the lint pass rides AFTER the build (the build is the product;
    // lint is the analysis on top). Warnings are reported, not fatal; an
    // absent clang-tidy dies honestly (the probe gate).
    if (g_lint) {
        const int lint_rc = run_lint_pass(g);
        if (lint_rc != 0) return lint_rc;
    }

    if (script_name) {
        const auto it = g.manifest.scripts.find(script_name);
        if (it == g.manifest.scripts.end()) {
            std::fprintf(stderr,
                         "vcpm: error: manifest declares no \"%s\" script",
                         script_name);
            if (!g.manifest.scripts.empty()) {
                std::fputs(" (declared:", stderr);
                for (const auto& kv : g.manifest.scripts)
                    std::fprintf(stderr, " %s", kv.first.c_str());
            }
            std::fputs("\n", stderr);
            return 1;
        }
        // V9: {deps_inc}/{deps_lib} substitute before sh sees the script.
        return run_script(g.root_s, expand_script_tokens(it->second, g.ext_deps),
                          truncate_logs);
    }
    return 0;
}

// --- V11: compdb — the LSP contract on demand --------------------------------
//
// The lenient contract (same as cmd_install): the first non-flag token is the
// manifest path; --link places a root-relative symlink at the project root
// (the universal clangd/VS Code/Neovim convention; the DB FILENAME is law).
int cmd_compdb(int argc, char** argv) {
    // V14-R2: the axis is stripped first — --target is a known citizen
    // here, not an "unknown flag".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    bool link = false;
    std::string manifest;
    for (const auto& arg : args) {
        const std::string_view a = arg;
        if (a == "--link") {
            link = true;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%s'\n",
                         std::string(a).c_str());
            return 1;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";

    const auto g = generate_project(manifest);
    if (!g.ok) return 1;
    // For THIS verb the DB is the product: its failure is the command's
    // failure (the honest warning already rode stderr from birth_compile_db).
    if (!g.db_ok) return 1;

    if (link) {
        const fs::path link_path = fs::path(g.root_s) / "compile_commands.json";
        const std::string target = g_build_prefix + "/compile_commands.json";
        std::error_code ec;
        // Sacred law: a REGULAR FILE in the way is an honest error, never
        // clobbered. Symlinks (including dangling ones) are vcpm's own
        // output — recreated idempotently.
        if (fs::symlink_status(link_path, ec).type() == fs::file_type::regular) {
            std::fprintf(stderr,
                         "vcpm: error: %s is a regular file; refusing to "
                         "clobber it with a symlink\n",
                         link_path.string().c_str());
            return 1;
        }
        fs::remove(link_path, ec); // no-op if absent; removes the link itself
        fs::create_symlink(target, link_path, ec);
        if (ec) {
            std::fprintf(stderr, "vcpm: error: cannot link %s -> %s: %s\n",
                         link_path.string().c_str(), target.c_str(),
                         ec.message().c_str());
            return 1;
        }
    }

    std::printf("vcpm: wrote %s (%zu entries)\n",
                (fs::path(g.root_s) / ".build" / "compile_commands.json")
                    .string()
                    .c_str(),
                g.db_entries);
    return 0;
}

// --- V20-R1: export — the IDE doorway ---------------------------------------
//
// `vcpm export <ide> --out <dir>` lowers the RESOLVED graph into the
// canonical deterministic JSON IR at <dir>/export-ir.json AND renders the
// multi-file IDE bundle from it (R2: the template engine). The closed IDE
// set: vs2022 | xcode. THE COMMANDER'S LAW: no template lives in this
// repo — bundles resolve at RUNTIME: --template-dir <path> (the bundle
// dir itself) > $VCPM_TEMPLATE_PATH/<ide> >
// ~/.local/share/vcpm/templates/<ide>; absent: the honest death naming
// every location searched (never a silent IR-only export). --out is
// REQUIRED — the bundle needs a home, and a silent default is a lie. The
// target axis is a known citizen here (the spec's own CLI example carries
// --target).

int cmd_export(int argc, char** argv) {
    // V14-R2: the axis is stripped first — --target is a known citizen
    // here, not an "unknown flag".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;

    std::string ide, out, template_dir;
    std::vector<std::string> positional;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--out") {
            if (i + 1 >= args.size()) {
                std::fputs("vcpm export: --out needs a directory\n", stderr);
                return 1;
            }
            out = args[++i];
        } else if (a == "--template-dir") {
            if (i + 1 >= args.size()) {
                std::fputs("vcpm export: --template-dir needs a path\n",
                           stderr);
                return 1;
            }
            template_dir = args[++i];
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%s'\n",
                         a.c_str());
            return 1;
        } else {
            positional.push_back(a);
        }
    }
    if (positional.empty()) {
        std::fputs("vcpm export: missing <ide> (built-in: vs2022, xcode)\n",
                   stderr);
        return 1;
    }
    ide = positional[0];
    if (ide != "vs2022" && ide != "xcode") {
        std::fprintf(stderr,
                     "vcpm: error: unknown IDE '%s' — built-in exporters: "
                     "vs2022, xcode\n",
                     ide.c_str());
        return 1;
    }
    if (out.empty()) {
        std::fputs("vcpm export: --out <dir> is required\n", stderr);
        return 1;
    }
    const std::string manifest =
        positional.size() > 1 ? positional[1] : "vcpm.json";

    // THE BUNDLE LAW, fail fast: resolve + load the bundle BEFORE any
    // product is written — a missing or malformed bundle dies with zero
    // side effects (no half-rendered bundles, no stray .build).
    const auto found =
        vcpm::template_engine::find_bundle(ide, template_dir);
    if (!found.ok) {
        std::fprintf(stderr, "vcpm: error: %s\n", found.searched.c_str());
        return 1;
    }
    const auto bl = vcpm::template_engine::load_bundle(found.dir);
    if (!bl.ok) {
        std::fprintf(stderr, "vcpm: error: bundle '%s': %s\n",
                     found.dir.string().c_str(), bl.error.c_str());
        return 1;
    }

    // The FULL resolution pipeline — the same one `build` rides (V13
    // merges, V14 when-fold, V15 probes): the IR is lowered from the
    // RESOLVED model, never from the raw file (the spec's own word).
    const auto g = generate_project(manifest);
    if (!g.ok) return 1;

    const platform_id plat = current_platform_identity();
    const vcpm::export_ir::platform_view pv{plat.os, plat.arch, plat.triple};
    const auto ir =
        vcpm::export_ir::lower(g.manifest, fs::path(g.root_s), pv);

    const fs::path out_dir = fs::path(out);
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (ec) {
        std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                     out.c_str(), ec.message().c_str());
        return 1;
    }
    const fs::path ir_path = out_dir / "export-ir.json";
    std::ofstream file(ir_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                     ir_path.string().c_str());
        return 1;
    }
    // THE DETERMINISM LAW, serialized: nlohmann's objects are ordered maps
    // (sorted keys) and every array is inserted in sorted order — two runs
    // are BYTE-IDENTICAL (the law, pinned by test_v20_export).
    file << ir.dump(2) << "\n";
    file.close();
    if (!file) {
        std::fprintf(stderr, "vcpm: error: write failed for %s\n",
                     ir_path.string().c_str());
        return 1;
    }

    // THE BUNDLE RENDERING — every bundle file, in bundle.json order:
    // project-level files render against the IR ROOT; "each" files render
    // ONCE PER ITEM of the named IR array (the item is the context). The
    // output path pattern renders through the SAME engine ({{name}}.vcxproj
    // → myapp.vcxproj); intermediate directories are born on demand.
    size_t rendered = 0;
    for (const auto& bf : bl.b.files) {
        std::ifstream tf(found.dir / bf.tmpl, std::ios::binary);
        if (!tf) {
            std::fprintf(stderr, "vcpm: error: cannot read template '%s'\n",
                         (found.dir / bf.tmpl).string().c_str());
            return 1;
        }
        std::ostringstream ts;
        ts << tf.rdbuf();
        const std::string tmpl_text = ts.str();

        auto render_pair = [&](const nlohmann::json& ctx,
                               const std::string& what) -> bool {
            const auto op = vcpm::template_engine::render(ctx, bf.out);
            if (!op.ok) {
                std::fprintf(stderr,
                             "vcpm: error: output path of '%s': %s\n",
                             what.c_str(), op.error.c_str());
                return false;
            }
            const auto tr = vcpm::template_engine::render(ctx, tmpl_text);
            if (!tr.ok) {
                std::fprintf(stderr, "vcpm: error: template '%s': %s\n",
                             bf.tmpl.c_str(), tr.error.c_str());
                return false;
            }
            const fs::path dst = out_dir / op.text;
            std::error_code dec;
            fs::create_directories(dst.parent_path(), dec);
            if (dec) {
                std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                             dst.parent_path().string().c_str(),
                             dec.message().c_str());
                return false;
            }
            std::ofstream of(dst, std::ios::binary | std::ios::trunc);
            if (!of) {
                std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                             dst.string().c_str());
                return false;
            }
            of << tr.text;
            of.close();
            if (!of) {
                std::fprintf(stderr, "vcpm: error: write failed for %s\n",
                             dst.string().c_str());
                return false;
            }
            ++rendered;
            return true;
        };

        if (bf.each.empty()) {
            if (!render_pair(ir, bf.out)) return 1;
        } else {
            const nlohmann::json* arr =
                vcpm::template_engine::resolve(ir, bf.each);
            if (arr == nullptr || !arr->is_array()) {
                std::fprintf(stderr,
                             "vcpm: error: template '%s': \"each\" path"
                             " '%s' is not an array in the IR\n",
                             bf.tmpl.c_str(), bf.each.c_str());
                return 1;
            }
            for (const auto& item : *arr)
                if (!render_pair(item, bf.out)) return 1;
        }
    }
    std::printf("vcpm: wrote %s + %zu bundle file(s) (%s)\n",
                ir_path.string().c_str(), rendered, ide.c_str());
    return 0;
}

// --- V18-R2: init — the zero-friction scaffold -------------------------------
//
// `vcpm init [--app|--lib]` scaffolds an idiomatic, immediately buildable
// project in the CURRENT directory: vcpm.json + src/main.cpp +
// tests/test_smoke.cpp + .clangd (CompilationDatabase: .build — the LSP
// contract; compdb rides generate_project, so the first `vcpm build` births
// it). The proof of the scaffold is the LIFECYCLE: build, run, test — all
// wired through the manifest's own scripts. THE REFUSAL LAW: the manifest is
// the project's identity — any scaffold target already present dies naming
// it, never an overwrite. --app and --lib are mutually exclusive (one shape
// per project); the default is --app.

int cmd_init(int argc, char** argv) {
    bool want_app = false, want_lib = false;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--app") {
            want_app = true;
            continue;
        }
        if (a == "--lib") {
            want_lib = true;
            continue;
        }
        std::fprintf(stderr, "vcpm init: unexpected argument \"%s\"\n",
                     a.c_str());
        return 1;
    }
    if (want_app && want_lib) {
        std::fputs("vcpm init: --app and --lib are mutually exclusive\n",
                   stderr);
        return 1;
    }
    const bool lib = want_lib;

    // THE REFUSAL LAW: never an overwrite. The manifest is the identity; the
    // sources are the content — any one of them present means a project (or
    // a collision) already lives here.
    for (const char* f :
         {"vcpm.json", "src/main.cpp", "tests/test_smoke.cpp"}) {
        std::error_code ec;
        if (fs::exists(f, ec)) {
            std::fprintf(stderr,
                         "vcpm init: refusing to overwrite %s — this "
                         "directory already looks like a project\n",
                         f);
            return 1;
        }
    }

    // The project name: the directory's OWN name (the platform's words —
    // nothing invented). JSON-string-escaped (a pathologic dir name dies in
    // the parser, not in the scaffold).
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    std::string name = ec ? std::string("vcpm-project")
                          : cwd.filename().string();
    std::string escaped;
    for (const char c : name) {
        if (c == '"' || c == '\\') escaped += '\\';
        escaped += c;
    }
    name = escaped;

    // THE SCAFFOLD. App: an app + tests target, start + test scripts. Lib:
    // a lib + a tests target that LINKS it (the in-project lib channel —
    // the array form of "deps"), a test script. Both: the smoke test
    // proves the lifecycle (app: trivially true; lib: it calls the lib).
    // The test script names .build/bin/test_smoke per the V7 law: a test
    // target with glob src expands PER FILE — every source becomes its own
    // standalone binary named after its stem (the re-glob IS the feature).
    const std::string manifest =
        lib
            ? R"JSON({
  "name": ")JSON" + name + R"JSON(",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "lib": { "type": "lib", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"], "deps": ["lib"] }
  },
  "scripts": {
    "test": ".build/bin/test_smoke"
  }
})JSON"
            : R"JSON({
  "name": ")JSON" + name + R"JSON(",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "app": { "type": "app", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"] }
  },
  "scripts": {
    "start": ".build/bin/app",
    "test": ".build/bin/test_smoke"
  }
})JSON";
    const std::string main_cpp =
        lib
            ? std::string(
                  "// The scaffold's library: one function, no main — the\n"
                  "// smoke test calls it (the lib channel, proven).\n"
                  "int scaffold_answer() { return 42; }\n")
            : std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int main() {\n"
                  "    std::printf(\"hello from vcpm\\n\");\n"
                  "    return 0;\n"
                  "}\n");
    const std::string smoke_cpp =
        lib
            ? std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int scaffold_answer(); // declared here; defined in "
                  "src/main.cpp\n"
                  "\n"
                  "int main() {\n"
                  "    if (scaffold_answer() != 42) {\n"
                  "        std::printf(\"smoke failed: scaffold_answer() "
                  "!= 42\\n\");\n"
                  "        return 1;\n"
                  "    }\n"
                  "    std::printf(\"smoke ok\\n\");\n"
                  "    return 0;\n"
                  "}\n")
            : std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int main() {\n"
                  "    std::printf(\"smoke ok\\n\");\n"
                  "    return 0;\n"
                  "}\n");
    const std::string clangd = "CompilationDatabase: .build\n";

    struct scaffold_file {
        const char* path;
        const std::string& content;
    };
    const scaffold_file files[] = {
        {"vcpm.json", manifest},
        {"src/main.cpp", main_cpp},
        {"tests/test_smoke.cpp", smoke_cpp},
        {".clangd", clangd},
    };
    for (const auto& f : files) {
        std::error_code fec;
        fs::create_directories(fs::path(f.path).parent_path(), fec);
        std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
        out << f.content;
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm init: cannot write %s\n", f.path);
            return 1;
        }
    }
    std::printf("vcpm: scaffolded %s project \"%s\" in %s\n",
                lib ? "lib" : "app", name.c_str(), cwd.string().c_str());
    return 0;
}

// --- V18-R3: package — the release archive ------------------------------------
//
// `vcpm package [--format tar.zst|zip] [--prefix <dir>] [vcpm.json]` bundles
// the STAGED install tree into a distributable archive. The receipt
// (<prefix>/share/<name>/.vcpm-receipt.json — V12's staging truth) is the
// manifest of record: every listed file is VERIFIED (existence + SHA-256 —
// a mismatch dies naming the file, expected AND actual) before anything is
// bundled. The receipt itself rides the archive (self-describing — the
// recipient verifies and uninstalls). THE REPRODUCIBILITY LAW (the spec's
// own word): the tar.zst channel is byte-identical across runs — sorted
// members, fixed mtime (@0), fixed ownership (0/0, numeric), deterministic
// compression. .deb awaits a deb box (the probe law — dpkg-deb decides;
// ledgered, not built).

int cmd_package(int argc, char** argv) {
    std::string format = "tar.zst";
    std::string prefix;
    std::string manifest = "vcpm.json";
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--format" || a.rfind("--format=", 0) == 0) {
            if (a == "--format") {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--format' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                format = argv[++i];
            } else {
                format = a.substr(9);
            }
            continue;
        }
        if (a == "--prefix" || a.rfind("--prefix=", 0) == 0) {
            if (a == "--prefix") {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--prefix' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                prefix = argv[++i];
            } else {
                prefix = a.substr(9);
            }
            continue;
        }
        manifest = a; // the positional contract (the manifest path)
    }
    // THE CLOSED SET: an unknown format dies HERE, naming the members —
    // never a mystery archive at the end.
    if (format != "tar.zst" && format != "zip") {
        std::fprintf(stderr,
                     "vcpm: error: unknown package format \"%s\" (the closed"
                     " set: tar.zst, zip)\n",
                     format.c_str());
        return 1;
    }
    // The prefix law (the install law's own posture): the flag is intent,
    // the env is ambient, neither is a lie.
    if (prefix.empty()) {
        if (const char* env = std::getenv("VCPM_PREFIX"); env && *env)
            prefix = env;
    }
    if (prefix.empty()) {
        std::fputs("vcpm: error: no prefix given; pass --prefix <dir> or set"
                   " VCPM_PREFIX\n",
                   stderr);
        return 1;
    }

    // The manifest: the name + the version (the total parser's channel —
    // invalid JSON dies with its own file:line:col diagnostics).
    std::ifstream min(manifest, std::ios::binary);
    std::ostringstream mss;
    mss << min.rdbuf();
    const auto vr = vcpm::manifest::validate(mss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const std::string& name = vr.manifest.name;

    // THE RECEIPT — the V12 staging truth. Absent: honest death naming the
    // path (the install-first pointer, not a mystery).
    const fs::path receipt_path =
        fs::path(prefix) / "share" / name / ".vcpm-receipt.json";
    std::error_code ec;
    if (!fs::is_regular_file(receipt_path, ec)) {
        std::fprintf(stderr,
                     "vcpm: error: no install receipt at %s; run `vcpm"
                     " install --prefix <dir>` first\n",
                     receipt_path.string().c_str());
        return 1;
    }
    std::ifstream rin(receipt_path, std::ios::binary);
    std::ostringstream rss;
    rss << rin.rdbuf();
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(rss.str());
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s is not valid JSON: %s\n",
                     receipt_path.string().c_str(), e.what());
        return 1;
    }
    if (!doc.contains("files") || !doc["files"].is_object()) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s has no \"files\" object\n",
                     receipt_path.string().c_str());
        return 1;
    }

    // VERIFY EVERY LISTED FILE (existence + SHA-256) — the receipt is the
    // manifest of record; a tampered tree dies naming the file, expected
    // AND actual (the debug gold). std::map: iteration order is the sorted
    // law, made explicit (nlohmann objects are ordered maps too — the
    // receipt was dumped sorted).
    std::map<std::string, std::string> listed;
    for (auto it = doc["files"].begin(); it != doc["files"].end(); ++it) {
        if (!it.value().is_string()) {
            std::fprintf(stderr,
                         "vcpm: error: receipt entry \"%s\" has a non-string"
                         " hash\n",
                         it.key().c_str());
            return 1;
        }
        listed[it.key()] = it.value().get<std::string>();
    }
    std::vector<std::string> files;
    for (const auto& kv : listed) {
        const fs::path f = fs::path(prefix) / kv.first;
        if (!fs::is_regular_file(f, ec)) {
            std::fprintf(stderr,
                         "vcpm: error: receipt lists \"%s\" but it is"
                         " missing under %s\n",
                         kv.first.c_str(), prefix.c_str());
            return 1;
        }
        std::ifstream fin(f, std::ios::binary);
        std::ostringstream bytes;
        bytes << fin.rdbuf();
        const std::string actual = vcpm::sha256::hex(bytes.str());
        if (actual != kv.second) {
            std::fprintf(stderr,
                         "vcpm: error: receipt hash mismatch for \"%s\""
                         " (expected %s, got %s)\n",
                         kv.first.c_str(), kv.second.c_str(),
                         actual.c_str());
            return 1;
        }
        files.push_back(kv.first);
    }
    // The receipt itself rides the archive (self-describing: the recipient
    // verifies, uninstalls, and knows what it holds).
    files.push_back(
        "share/" + name + "/.vcpm-receipt.json");
    std::sort(files.begin(), files.end());

    // The archive name: <name>[-<version>].<ext> (the version when declared
    // — the manifest's own words, V15-R2).
    const std::string ext = (format == "zip") ? "zip" : "tar.zst";
    const std::string archive =
        name + (vr.manifest.version.empty() ? std::string()
                                            : "-" + vr.manifest.version) +
        "." + ext;

    // THE TWO SHAPES. tar.zst: the reproducibility law baked into the
    // invocation — sorted members (--sort=name), fixed mtime (--mtime=@0),
    // fixed ownership (--owner=0 --group=0 --numeric-owner); zstd compresses
    // deterministically. zip: -X (no extra fields), sorted member list.
    std::string cmd;
    if (format == "tar.zst") {
        cmd = "tar --sort=name --mtime='@0' --owner=0 --group=0"
              " --numeric-owner -C '" +
              prefix + "' -cf -";
        for (const auto& f : files) cmd += " '" + f + "'";
        // zstd -f: re-packaging OVERWRITES (a release archive is a build
        // artifact — idempotent by law; zstd's default refuses, and the
        // refusal once made a reproducibility check pass by accident).
        cmd += " | zstd -q -f -o '" + archive + "'";
    } else {
        // zip against an existing archive UPDATES it (stale entries persist
        // — an idempotence lie): the fresh-archive law, rm -f first (a
        // release archive is a build artifact, like every ninja output).
        cmd = "rm -f '" + fs::absolute(archive, ec).string() +
              "' && cd '" + prefix + "' && zip -q -X '" +
              fs::absolute(archive, ec).string() + "'";
        for (const auto& f : files) cmd += " '" + f + "'";
    }
    std::string out;
    if (capture_cmd(cmd, out) != 0) {
        std::fprintf(stderr, "vcpm: error: packaging failed:\n%s\n",
                     out.c_str());
        return 1;
    }
    std::printf("vcpm: packaged %zu files to %s\n", files.size(),
                archive.c_str());
    return 0;
}

// --- V23-R7: the licensePolicy copyleft gate --------------------------------

// The licensePolicy glob matcher: '*' matches any sequence — the policy's
// patterns are SPDX-id globs ("GPL-*", "AGPL-*"). The two-pointer wildcard
// match; no '?' or '[]' (the policy's vocabulary is '*', exact, prefix,
// suffix). A pattern with no '*' is an exact match.
bool license_glob_match(const std::string& pat, const std::string& str) {
    std::size_t p = 0, s = 0;
    std::size_t star = std::string::npos, mark = 0;
    while (s < str.size()) {
        if (p < pat.size() && pat[p] == str[s]) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = s;
        } else if (star != std::string::npos) {
            p = star + 1;
            s = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

// V23-R11: THE EXEMPTION LAW — a scoped dep the policy exempts is skipped by
// the gate. The Commander's ruling (stone tablet, 2026-12-16): scope is an
// open vocabulary (dev/ci/qa/staging/whatever); ignoreDevDeps exempts the
// "dev" scope; ignoreScopes exempts each named scope. An UNSCOPED dep is
// NEVER exempt (production is always gated) — the exemption is opt-in, never
// automatic.
bool dep_scope_exempt(const std::string& scope,
                      const vcpm::manifest::license_policy_block& policy) {
    if (scope.empty()) return false; // unscoped = production = gated
    if (scope == "dev" && policy.ignoreDevDeps) return true;
    for (const auto& s : policy.ignoreScopes)
        if (s == scope) return true;
    return false;
}

// V23-R12: THE TRANSITIVE PROVENANCE GRAPH. One node per package the gate
// must judge: the root project, the top-level deps (their scopes from the
// manifest, their licenses from the channel evidence), and every transitive
// package the resolved graph reaches. Edges are "A depends on B". The gate
// walks it to name the FULL chain for a BURIED violation (app -> mid -> gpl)
// — a copyleft dep two edges down is still copyleft; the honor law does not
// stop at the top level. THE HONOR LAW extends: a transitive package with no
// license evidence is NOASSERTION, never a fabrication.
struct prov_node {
    std::string license;           // the license the gate judges
    std::string version;           // the resolved version (evidence)
    std::string scope;             // V23-R11: "" = unscoped = gated
    std::vector<std::string> deps; // outgoing edges (dep names)
    // V23-R13: the channel a transitive node came from ("vcpkg" = the graph
    // cache, "git" = a lock git-pin edge, "" = a top-level dep). --full-closure
    // uses it to build the honest purl (a vcpkg package is pkg:vcpkg/..., a
    // native package is pkg:generic/...). The gate never reads it.
    std::string channel;
};

struct prov_graph {
    std::string root;                       // the project name
    std::map<std::string, prov_node> nodes; // name -> node (sorted)
};

// THE CHAIN: the shortest path root -> ... -> target, rendered "a -> b -> c".
// A target the graph cannot reach (a malformed edge) degrades to "root ->
// target" — the chain names what it knows, honestly. BFS over a FIFO queue;
// deterministic (the graph's nodes are a sorted std::map).
std::string prov_chain(const prov_graph& g, const std::string& target) {
    std::map<std::string, std::string> prev;
    std::vector<std::string> queue{g.root};
    prev[g.root] = g.root;
    for (size_t head = 0; head < queue.size(); ++head) {
        const std::string& cur = queue[head];
        if (cur == target) break;
        auto it = g.nodes.find(cur);
        if (it == g.nodes.end()) continue;
        for (const auto& d : it->second.deps)
            if (prev.find(d) == prev.end()) {
                prev[d] = cur;
                queue.push_back(d);
            }
    }
    if (prev.find(target) == prev.end()) return g.root + " -> " + target;
    std::vector<std::string> path;
    for (std::string cur = target; cur != g.root; cur = prev[cur])
        path.push_back(cur);
    path.push_back(g.root);
    std::reverse(path.begin(), path.end());
    std::string chain = path[0];
    for (size_t i = 1; i < path.size(); ++i) chain += " -> " + path[i];
    return chain;
}

// THE GRAPH CACHE: .dependencies/vcpm-graph.json — the vcpkg channel's
// depend-info closure, normalized and cached at install ({"graphVersion":N,
// "packages":{name:{version,license,deps}}}). ABSENT or MALFORMED = honest
// degrade (no transitive edges): the cache is vcpm's own artifact, and a
// corrupt one must never crash the gate. A cache package already a top-level
// node gets its edges merged; a new package becomes a transitive node (the
// cache's license — empty degrades to NOASSERTION — and scope "" = gated).
void add_graph_cache(prov_graph& graph, const fs::path& deps_dir) {
    std::ifstream in(deps_dir / "vcpm-graph.json", std::ios::binary);
    if (!in) return; // absent: honest degrade
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto pr = vcpm::json::parse(ss.str(), "vcpm-graph.json");
    if (!pr.ok || !pr.value.is_object()) return; // malformed: honest degrade
    const auto& root = pr.value;
    if (!root.contains("packages") || !root["packages"].is_object()) return;
    for (auto it = root["packages"].begin(); it != root["packages"].end();
         ++it) {
        if (!it.value().is_object()) continue;
        prov_node n;
        const auto& pkg = it.value();
        if (pkg.contains("license") && pkg["license"].is_string())
            n.license = pkg["license"].get<std::string>();
        if (pkg.contains("version") && pkg["version"].is_string())
            n.version = pkg["version"].get<std::string>();
        if (pkg.contains("deps") && pkg["deps"].is_array())
            for (const auto& d : pkg["deps"])
                if (d.is_string() && !d.get<std::string>().empty())
                    n.deps.push_back(d.get<std::string>());
        auto existing = graph.nodes.find(it.key());
        if (existing == graph.nodes.end()) {
            if (n.license.empty()) n.license = "NOASSERTION";
            n.channel = "vcpkg"; // V23-R13: the cache is the vcpkg channel
            graph.nodes[it.key()] = n;
        } else {
            for (const auto& d : n.deps) {
                const auto& cur = existing->second.deps;
                if (std::find(cur.begin(), cur.end(), d) == cur.end())
                    existing->second.deps.push_back(d);
            }
        }
    }
}

// The lock's git-pin edges (V21-R4's v2 `deps`): a git dep's own vcpm.json
// demands. Merged as outgoing edges; a git dep not already a node becomes one
// (license NOASSERTION — its evidence is the native channel, read separately;
// the gate degrades honestly rather than fabricate).
void add_lock_git_edges(prov_graph& graph,
                        const vcpm::lockfile::model& lock) {
    for (const auto& kv : lock.git) {
        if (kv.second.deps.empty()) continue;
        auto it = graph.nodes.find(kv.first);
        if (it == graph.nodes.end()) {
            prov_node n;
            n.license = "NOASSERTION";
            n.deps = kv.second.deps;
            n.channel = "git"; // V23-R13: a lock git-pin edge is the git channel
            graph.nodes[kv.first] = n;
        } else {
            for (const auto& d : kv.second.deps) {
                const auto& cur = it->second.deps;
                if (std::find(cur.begin(), cur.end(), d) == cur.end())
                    it->second.deps.push_back(d);
            }
        }
    }
}

// V23-R13: the provenance graph builder — root + top-level deps (their scopes
// from the manifest, their licenses from the channel evidence) + the
// transitive closure (the graph cache + the lock's git-pin edges). SHARED by
// the gate (--check-licenses) and the full-closure SBOM (--full-closure): one
// resolution, two consumers. The top-level components ride as-is; the cache
// and the lock's git pins supply the transitive edges.
prov_graph build_prov_graph(const vcpm::manifest::model& model,
                            const vcpm::sbom::document& doc,
                            const vcpm::lockfile::model& lock,
                            const fs::path& deps_dir) {
    prov_graph graph;
    graph.root = model.name;
    prov_node root_node;
    for (const auto& c : doc.components)
        root_node.deps.push_back(c.name);
    graph.nodes[model.name] = root_node;
    for (const auto& c : doc.components) {
        prov_node n;
        n.license = c.license;
        n.version = c.version;
        n.scope = c.scope;
        graph.nodes[c.name] = n;
    }
    add_graph_cache(graph, deps_dir);
    add_lock_git_edges(graph, lock);
    return graph;
}

// Evaluate the manifest's licensePolicy across the provenance graph. THE
// FAILURE MODES (the manifest's own words): an explicit deny match, OR an
// unknown license (NOASSERTION / empty) when allowUnknown is explicitly false.
// Returns the first violation as the FULL provenance chain ("app -> mid ->
// dep (license)"); an empty string means clean. A project with NO licensePolicy
// has nothing to enforce — clean by construction. V23-R12: the walk covers the
// transitive closure, so a BURIED violation is caught and its whole chain
// named; the exemption law (V23-R11) still applies per node.
std::string license_policy_violation(const prov_graph& graph,
                                     const vcpm::manifest::model& model) {
    const auto& policy = model.license_policy;
    if (!policy.has_policy) return "";
    for (const auto& kv : graph.nodes) {
        const std::string& name = kv.first;
        if (name == graph.root) continue; // the project itself is not a dep
        const auto& node = kv.second;
        // THE EXEMPTION LAW (V23-R11): a scoped dep the policy exempts is
        // skipped — the copyleft tool used locally, never shipped.
        if (dep_scope_exempt(node.scope, policy)) continue;
        const std::string& lic = node.license;
        const bool unknown = lic.empty() || lic == "NOASSERTION";
        for (const auto& glob : policy.deny)
            if (license_glob_match(glob, lic))
                return prov_chain(graph, name) + " (" +
                       (unknown ? "NOASSERTION" : lic) + ") — denied by policy";
        if (unknown && !policy.allowUnknown)
            return prov_chain(graph, name) +
                   " (NOASSERTION) — unknown license, allowUnknown is false";
    }
    return "";
}

// --- V23-R6: the SBOM CLI ---------------------------------------------------

// `vcpm sbom` — fill the document model from the resolved graph + license
// evidence, then emit a deterministic CycloneDX 1.6 or SPDX 2.3 document.
//
// THE HONOR LAW governs every channel: a license rides only when a source
// states it. The vcpkg channel reads the installed port's vcpkg.spdx.json;
// the native (path/git) channels read the package's own vcpm.json / LICENSE;
// the SDK channel reads the locator's declaration. A channel with no evidence
// degrades to NOASSERTION — honestly, never a fabrication, never a crash.
//
// THE REPRODUCIBLE LAW is inherited from the emitters (R5): no wall-clock
// timestamp, every array sorted — two emissions of one graph are byte-identical.
int cmd_sbom(int argc, char** argv) {
    std::string format = "cyclonedx";
    std::string out_path;
    std::string manifest; // empty = the default vcpm.json
    bool check_licenses = false; // V23-R7: the copyleft gate, not an emission
    bool full_closure = false;   // V23-R13: emit the transitive closure too
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--check-licenses") {
            check_licenses = true;
        } else if (a == "--full-closure") {
            full_closure = true; // V23-R13: the bean-counters' full graph
        } else if (a == "--format") {
            if (i + 1 >= argc) {
                std::fputs("vcpm: error: flag '--format' requires a value\n",
                           stderr);
                return 1;
            }
            format = argv[++i];
        } else if (a.rfind("--format=", 0) == 0) {
            format = a.substr(9);
        } else if (a == "--out") {
            if (i + 1 >= argc) {
                std::fputs("vcpm: error: flag '--out' requires a value\n",
                           stderr);
                return 1;
            }
            out_path = argv[++i];
        } else if (a.rfind("--out=", 0) == 0) {
            out_path = a.substr(6);
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        } else if (manifest.empty()) {
            manifest = a;
        }
    }
    if (format != "cyclonedx" && format != "spdx") {
        std::fprintf(stderr,
                     "vcpm: error: unknown SBOM format '%s' (expected "
                     "cyclonedx or spdx)\n",
                     format.c_str());
        return 1;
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
    const auto& model = vr.manifest;

    // The root + the deps dir (absolute WITHOUT symlink resolution — the
    // invocation contract's own posture, the install path's precedent).
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    // The lock is OPTIONAL here: a missing lock degrades honestly (the SBOM
    // still rides the declared graph), a corrupt one dies at parse time (the
    // total-parser law extends to the lock).
    vcpm::lockfile::model lock;
    if (!read_lockfile(root, lock)) return 1;

    // The vcpkg channel's triplet: scan .dependencies/installed/. EXACTLY one
    // triplet gives the evidence dir; zero (no install) or many (ambiguous)
    // degrade every vcpkg dep to NOASSERTION — the honor law, never a guess.
    std::string triplet;
    const auto triplets = scan_triplets((deps_dir / "installed").string());
    if (triplets.size() == 1) triplet = triplets[0];

    // Fill the document: the root, then one component per declared dep.
    vcpm::sbom::document doc;
    doc.root.name = model.name;
    doc.root.version = model.version;
    doc.root.purl = "pkg:generic/" + model.name +
                    (model.version.empty() ? "" : "@" + model.version);
    doc.root.license = model.license; // honor law: empty = absent

    for (const auto& kv : model.deps) {
        const std::string& name = kv.first;
        const auto& dep = kv.second;
        vcpm::sbom::component c;
        c.name = name;
        // The honor law's default: NO evidence. The channel calls below
        // REPLACE this wholesale; the registry / no-triplet branches keep it,
        // so every no-evidence dep degrades to the SAME honest NOASSERTION.
        vcpm::licenses::evidence ev;
        ev.license = "NOASSERTION";
        ev.source = "none";

        if (dep.source_kind.empty()) {
            // THE VCPKG CHANNEL: the resolved version rides the lock; the
            // license rides the installed port's own SPDX document.
            auto it = lock.deps.find(name);
            c.version = it != lock.deps.end() ? it->second : std::string();
            c.purl = "pkg:vcpkg/" + name +
                     (c.version.empty() ? "" : "@" + c.version);
            if (!triplet.empty())
                ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir,
                                                               triplet, name);
        } else if (dep.source_kind == "path") {
            // THE NATIVE (PATH) CHANNEL: the package's own vcpm.json / LICENSE.
            c.purl = "pkg:generic/" + name;
            ev = vcpm::licenses::from_native_package(
                fs::path(root_s) / dep.source_path, name);
        } else if (dep.source_kind == "git") {
            // THE NATIVE (GIT) CHANNEL: the clone at .dependencies/vcpm/<name>;
            // the resolved commit rides the lock's git pin.
            auto git_it = lock.git.find(name);
            c.version = git_it != lock.git.end() ? git_it->second.rev
                                                 : std::string();
            c.purl = "pkg:generic/" + name +
                     (c.version.empty() ? "" : "@" + c.version);
            ev = vcpm::licenses::from_native_package(deps_dir / "vcpm" / name,
                                                     name);
        } else if (dep.source_kind == "sdk") {
            // THE SDK CHANNEL: the locator's declaration IS the evidence.
            c.purl = "pkg:generic/" + name;
            auto sdk_it = model.sdks.find(name);
            if (sdk_it != model.sdks.end())
                ev = vcpm::licenses::from_sdk_locator(sdk_it->second, name);
        } else {
            // A registry dep (or any future kind): no installed evidence to
            // read at this point — the honest NOASSERTION degrade.
            c.purl = "pkg:generic/" + name;
        }

        c.license = ev.license;
        c.sha256 = ev.copyright_sha256;
        c.scope = dep.scope; // V23-R11: the scope rides the SBOM component
        doc.components.push_back(c);
        doc.root.depends_on.push_back(c.purl);
    }

    // V23-R7: --check-licenses runs the copyleft gate INSTEAD of emitting. The
    // evidence is already collected (the document above); the gate evaluates
    // the licensePolicy across it. A violation dies nonzero with the
    // provenance chain; a clean graph passes.
    if (check_licenses) {
        // V23-R12/R13: THE TRANSITIVE PROVENANCE GRAPH — the shared builder
        // (root + top-level deps + the graph cache + the lock's git-pin
        // edges). Absent cache = honest degrade: the graph is the top-level
        // deps only, and the gate behaves exactly as it did before R12.
        const prov_graph graph = build_prov_graph(model, doc, lock, deps_dir);
        const std::string violation = license_policy_violation(graph, model);
        if (!violation.empty()) {
            std::fprintf(stderr, "vcpm: error: license policy violation: %s\n",
                         violation.c_str());
            return 1;
        }
        // V23-R11: the clean pass reports the exemption count when any dep
        // was exempted (the copyleft tool used locally, never shipped).
        // V23-R12: the count covers the whole closure the gate walked (the
        // root is not a dep; transitive deps are unscoped, never exempt).
        size_t exempt = 0;
        if (model.license_policy.has_policy)
            for (const auto& kv : graph.nodes) {
                if (kv.first == graph.root) continue;
                if (dep_scope_exempt(kv.second.scope, model.license_policy))
                    ++exempt;
            }
        const size_t checked = (graph.nodes.size() - 1) - exempt;
        if (exempt > 0)
            std::printf("vcpm: license policy: clean (%zu dep%s checked, "
                        "%zu exempt)\n",
                        checked, checked == 1 ? "" : "s", exempt);
        else
            std::printf("vcpm: license policy: clean (%zu dep%s checked)\n",
                        checked, checked == 1 ? "" : "s");
        return 0;
    }

    // V23-R13: --full-closure widens the emitted SBOM to the FULL resolved
    // graph (the bean-counters' ask). The default SBOM stays top-level; the
    // closure rides the SAME graph the gate walks — one resolution, two
    // consumers. Absent cache = honest degrade: the closure is the top-level
    // deps only and the emission is unchanged.
    if (full_closure) {
        const prov_graph graph = build_prov_graph(model, doc, lock, deps_dir);
        // A name -> purl map of the current components (the edge targets).
        std::map<std::string, std::string> purl_of;
        for (const auto& c : doc.components) purl_of[c.name] = c.purl;
        // THE TRANSITIVE COMPONENTS: every graph node not already a component.
        // The purl is honest to the channel — a vcpkg package is pkg:vcpkg/...,
        // a native (git) package is pkg:generic/... (the honor law: a version
        // rides only when the evidence carries one).
        for (const auto& kv : graph.nodes) {
            const std::string& name = kv.first;
            if (name == graph.root) continue;
            if (purl_of.count(name)) continue; // already a component
            const auto& node = kv.second;
            vcpm::sbom::component c;
            c.name = name;
            c.version = node.version;
            c.license = node.license;
            if (node.channel == "vcpkg")
                c.purl = "pkg:vcpkg/" + name +
                         (node.version.empty() ? "" : "@" + node.version);
            else
                c.purl = "pkg:generic/" + name;
            doc.components.push_back(c);
            purl_of[name] = c.purl;
        }
        // THE EDGES: each component's depends_on = its graph deps' purls (the
        // emitter sorts them; a dep that is not a component is dropped, never a
        // dangling edge). The root's depends_on (the top-level deps) is untouched.
        for (auto& c : doc.components) {
            auto it = graph.nodes.find(c.name);
            if (it == graph.nodes.end()) continue;
            for (const auto& d : it->second.deps) {
                auto pit = purl_of.find(d);
                if (pit != purl_of.end()) c.depends_on.push_back(pit->second);
            }
        }
    }

    // Emit. THE REPRODUCIBLE LAW: the emitter's output is deterministic.
    const std::string text = (format == "spdx")
                                 ? vcpm::sbom::emit_spdx(doc)
                                 : vcpm::sbom::emit_cyclonedx(doc);
    if (out_path.empty()) {
        std::fputs(text.c_str(), stdout);
        std::fputc('\n', stdout);
    } else {
        std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write '%s'\n",
                         out_path.c_str());
            return 1;
        }
        out << text << "\n";
    }
    return 0;
}

// --- V23-R8: the `vcpm add` mutator ---------------------------------------
//
// THE FORMATTING LAW's machinery: vcpm.json keeps its bytes. The new member
// rides as ONE contiguous insertion into the raw text — every original byte
// stays where it was, the formatting and key order survive, and a blocked add
// never touches the disk at all. The scanner reads text nlohmann ALREADY
// parsed (the grammar is guaranteed; the scan only locates byte ranges). If a
// scan ever disagrees with the parser (it cannot, on accepted input), the
// mutation dies with an honest internal error — ZERO disk mutation.

// Decodes a JSON string literal (surrounding quotes included): the full
// escape set, \uXXXX with surrogate pairs folded to UTF-8. Hand-rolled hex —
// the total-parser law extends to the mutator (no throws, ever).
std::string json_string_decode(const std::string& lit) {
    std::string out;
    const auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    const auto utf8 = [&out](unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    };
    for (size_t i = 1; i + 1 < lit.size(); ++i) {
        if (lit[i] != '\\') {
            out += lit[i];
            continue;
        }
        if (i + 1 >= lit.size()) break; // unterminated escape — stop, honestly
        const char e = lit[++i];
        switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (i + 4 >= lit.size()) break;
                unsigned cp = 0;
                bool ok = true;
                for (int k = 1; k <= 4; ++k) {
                    const int d = hexval(lit[i + k]);
                    if (d < 0) {
                        ok = false;
                        break;
                    }
                    cp = cp * 16 + static_cast<unsigned>(d);
                }
                if (!ok) break;
                // Surrogate pair: a high surrogate followed by \uDC00-\uDFFF
                // folds into ONE code point (the Unicode law).
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 10 < lit.size() &&
                    lit[i + 5] == '\\' && lit[i + 6] == 'u') {
                    unsigned lo = 0;
                    bool lok = true;
                    for (int k = 0; k < 4; ++k) {
                        const int d = hexval(lit[i + 7 + k]);
                        if (d < 0) {
                            lok = false;
                            break;
                        }
                        lo = lo * 16 + static_cast<unsigned>(d);
                    }
                    if (lok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i += 10; // consume the low surrogate's \uXXXX
                    }
                }
                utf8(cp);
                break;
            }
            default: out += e; break; // unknown escape: the char itself (total)
        }
    }
    return out;
}

// Encodes a string as a JSON string literal (quotes + escapes — nlohmann's
// own encoder; the mutator never hand-rolls escaping of VALUES).
std::string json_string_encode(const std::string& s) {
    return nlohmann::json(s).dump();
}

// One member of a JSON object in DOCUMENT order, with its raw byte span.
struct raw_member {
    std::string key;    // decoded key (escapes resolved)
    size_t key_start;   // the key's opening quote
    size_t value_start; // the value's first byte
    size_t value_end;   // one PAST the value's last byte
    size_t colon_gap;   // bytes between the key's colon and the value — the
                        // style oracle: non-empty = the file pretty-prints
};

// Scans a JSON string literal at t[p] (the opening quote): returns one past
// the closing quote, npos if unterminated. Escapes are skipped, never parsed.
size_t scan_string_end(const std::string& t, size_t p) {
    for (size_t i = p + 1; i < t.size(); ++i) {
        if (t[i] == '\\') {
            ++i;
            continue;
        }
        if (t[i] == '"') return i + 1;
    }
    return std::string::npos;
}

// Scans the JSON value starting at t[p]: returns one past its last byte.
// Strings, {}[] nesting (string-aware), literals, and numbers — the grammar
// nlohmann already accepted, so a parsed manifest's text always scans.
size_t scan_value(const std::string& t, size_t p) {
    if (p >= t.size()) return std::string::npos;
    const char c = t[p];
    if (c == '"') return scan_string_end(t, p);
    if (c == '{' || c == '[') {
        size_t depth = 0;
        for (size_t i = p; i < t.size(); ++i) {
            if (t[i] == '"') {
                const size_t end = scan_string_end(t, i);
                if (end == std::string::npos) return std::string::npos;
                // end is ONE PAST the closing quote; the for's ++i must land
                // AT end — so i takes end-1 (the first attempt set i=end and
                // the ++i swallowed the ']' or '}' right after the string,
                // under-counting the depth; the pretty fixture passed only
                // because its newline absorbed the skip).
                i = end - 1;
                continue;
            }
            if (t[i] == '{' || t[i] == '[') ++depth;
            else if (t[i] == '}' || t[i] == ']') {
                if (depth == 0) return std::string::npos; // stray close
                if (--depth == 0) return i + 1;
            }
        }
        return std::string::npos;
    }
    if (c == 't')
        return t.compare(p, 4, "true") == 0 ? p + 4 : std::string::npos;
    if (c == 'n')
        return t.compare(p, 4, "null") == 0 ? p + 4 : std::string::npos;
    if (c == 'f')
        return t.compare(p, 5, "false") == 0 ? p + 5 : std::string::npos;
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t i = p;
        if (t[i] == '-') ++i;
        while (i < t.size()) {
            const char d = t[i];
            if ((d >= '0' && d <= '9') || d == '.' || d == 'e' || d == 'E' ||
                d == '+' || d == '-')
                ++i;
            else
                break;
        }
        return i;
    }
    return std::string::npos;
}

// Scans the object whose '{' sits at t[open]. Fills members (document order)
// and close (the matching '}'). False = malformed (impossible on nlohmann-
// accepted text; the caller dies with an honest internal error either way).
bool scan_object_members(const std::string& t, size_t open,
                         std::vector<raw_member>& members, size_t& close) {
    if (open >= t.size() || t[open] != '{') return false;
    const auto ws = [&t](size_t& i) {
        while (i < t.size() &&
               (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r'))
            ++i;
    };
    size_t i = open + 1;
    ws(i);
    if (i < t.size() && t[i] == '}') {
        close = i;
        return true; // the empty object
    }
    for (;;) {
        ws(i);
        if (i >= t.size() || t[i] != '"') return false;
        const size_t key_start = i;
        const size_t key_end = scan_string_end(t, i);
        if (key_end == std::string::npos) return false;
        i = key_end;
        ws(i);
        if (i >= t.size() || t[i] != ':') return false;
        ++i;
        const size_t gap_start = i;
        ws(i);
        const size_t gap = i - gap_start;
        const size_t vend = scan_value(t, i);
        if (vend == std::string::npos) return false;
        raw_member m;
        m.key = json_string_decode(t.substr(key_start, key_end - key_start));
        m.key_start = key_start;
        m.value_start = i;
        m.value_end = vend;
        m.colon_gap = gap;
        members.push_back(std::move(m));
        i = vend;
        ws(i);
        if (i >= t.size()) return false;
        if (t[i] == ',') {
            ++i;
            continue;
        }
        if (t[i] == '}') {
            close = i;
            return true;
        }
        return false;
    }
}

// The column indent of the line holding text[at]: the whitespace run just
// before the token, but ONLY when that run contains a newline (the token
// starts its line). No newline in the run = the token shares its line with
// preceding content — compact style, empty indent.
std::string line_indent(const std::string& t, size_t at) {
    size_t b = at;
    while (b > 0 && (t[b - 1] == ' ' || t[b - 1] == '\t')) --b;
    if (b > 0 && t[b - 1] == '\n') return t.substr(b, at - b);
    return "";
}

// What `vcpm add` declares: the vcpkg channel (spec), or a source (git/path/
// registry), optionally scoped (V23-R11).
struct new_dep {
    std::string name;
    std::string spec;     // the vcpkg version spec (empty for a source dep)
    std::string git;      // the git URL (empty for vcpkg/path/registry)
    std::string pin;      // the tag/rev value (git only)
    bool pin_is_tag;
    std::string path;     // the path dep's directory
    std::string registry; // the registry dep's declared registry (V13)
    std::string package;  // the registry dep's package name in it
    std::string scope;    // V23-R11: the open-vocabulary scope ("" = unscoped)
};

// The value text for the new member, in the file's own style. Strings are
// style-agnostic; the source objects carry their home's colon spacing.
// V23-R11: THE UNSCOPED VCPKG DEP stays the string form (the twin of the old
// wire shape); the scope member is what lifts it into the object form. The
// scope rides LAST in every object (it is the modifier).
std::string dep_value_text(const new_dep& dep, bool pretty) {
    const char* colon = pretty ? ": " : ":";
    const char* sep = pretty ? ", " : ",";
    if (dep.scope.empty() && dep.git.empty() && dep.path.empty() &&
        dep.registry.empty())
        return json_string_encode(dep.spec);
    std::string v = "{";
    bool first = true;
    const auto add = [&v, &first, colon, sep](const std::string& key,
                                              const std::string& val) {
        if (!first) v += sep;
        first = false;
        v += "\"" + key + "\"" + colon + val;
    };
    if (!dep.git.empty()) {
        add("git", json_string_encode(dep.git));
        if (!dep.pin.empty())
            add(dep.pin_is_tag ? "tag" : "rev", json_string_encode(dep.pin));
    } else if (!dep.path.empty()) {
        add("path", json_string_encode(dep.path));
    } else if (!dep.registry.empty()) {
        add("registry", json_string_encode(dep.registry));
        add("package", json_string_encode(dep.package));
    } else if (!dep.spec.empty()) {
        // V23-R11: the version spec in object clothing (a scoped vcpkg dep).
        add("spec", json_string_encode(dep.spec));
    }
    if (!dep.scope.empty())
        add("scope", json_string_encode(dep.scope));
    v += "}";
    return v;
}

// THE FORMATTING LAW's one insertion: place "name": <value> into the
// manifest text's deps object (creating the deps field when absent). Every
// original byte survives; the insertion is ONE contiguous string. Returns
// false (with an honest err) when the scan cannot place the member — the
// caller then dies with ZERO disk mutation.
bool mutate_manifest_add(const std::string& t, const new_dep& dep,
                         std::string& out, std::string& err) {
    // The root object: the first non-whitespace byte must be '{' (a validated
    // manifest always is).
    size_t p = 0;
    while (p < t.size() &&
           (t[p] == ' ' || t[p] == '\t' || t[p] == '\n' || t[p] == '\r'))
        ++p;
    if (p >= t.size() || t[p] != '{') {
        err = "manifest root is not a JSON object";
        return false;
    }
    std::vector<raw_member> root_members;
    size_t root_close = 0;
    if (!scan_object_members(t, p, root_members, root_close)) {
        err = "manifest root object failed to scan (internal)";
        return false;
    }
    if (root_close >= t.size() || t[root_close] != '}') {
        err = "root object scan disagrees with the text (internal)";
        return false;
    }

    // The style oracle: the FIRST member's colon gap. A validated manifest
    // always has members (the schema requires a name), but the empty root is
    // handled honestly anyway (totality).
    const bool root_pretty = !root_members.empty() &&
                             root_members[0].colon_gap > 0;
    const std::string root_indent =
        root_members.empty() ? std::string()
                             : line_indent(t, root_members.back().key_start);

    // Find the deps member (the DECODED key — an escaped spelling resolves).
    const raw_member* deps_m = nullptr;
    for (const auto& m : root_members)
        if (m.key == "deps") {
            deps_m = &m;
            break;
        }

    if (deps_m == nullptr) {
        // No deps field: append the new one after the root's last member —
        // key order preserved, the new field LAST.
        std::string deps_value;
        if (root_pretty) {
            // The value object rides the root's own line structure.
            deps_value = "{\n" + root_indent + "  " +
                         json_string_encode(dep.name) + ": " +
                         dep_value_text(dep, true) + "\n" + root_indent + "}";
        } else {
            deps_value = "{" + json_string_encode(dep.name) + ":" +
                         dep_value_text(dep, false) + "}";
        }
        std::string member = "\"deps\"";
        member += root_pretty ? ": " : ":";
        member += deps_value;
        if (root_members.empty()) {
            // The degenerate empty root (a validated manifest never is —
            // totality handles it anyway): the field goes right after '{'.
            out = t.substr(0, p + 1) + member + t.substr(p + 1);
            return true;
        }
        const size_t ins_at = root_members.back().value_end;
        const std::string ins =
            (root_pretty ? ",\n" + root_indent : std::string(",")) + member;
        out = t.substr(0, ins_at) + ins + t.substr(ins_at);
        return true;
    }

    // The deps field exists. Scan its object.
    std::vector<raw_member> deps_members;
    size_t deps_close = 0;
    const size_t deps_open = deps_m->value_start;
    if (deps_open >= t.size() || t[deps_open] != '{') {
        err = "the deps field is not a JSON object (internal)";
        return false;
    }
    if (!scan_object_members(t, deps_open, deps_members, deps_close)) {
        err = "the deps object failed to scan (internal)";
        return false;
    }
    if (deps_close >= t.size() || t[deps_close] != '}') {
        err = "deps object scan disagrees with the text (internal)";
        return false;
    }

    if (deps_members.empty()) {
        // The empty object receives the member in place. Its own inner
        // whitespace is the style oracle: a newline inside = the object
        // pretty-prints (the member joins its line structure); otherwise
        // compact. (Well-formedness guarantees the inner span is pure
        // whitespace — the object is empty.)
        const std::string inner =
            t.substr(deps_open + 1, deps_close - deps_open - 1);
        const size_t nl = inner.find_last_of('\n');
        std::string ins;
        if (nl != std::string::npos) {
            const std::string close_indent = inner.substr(nl + 1);
            ins = "\n" + close_indent + "  " + json_string_encode(dep.name) +
                  ": " + dep_value_text(dep, true);
        } else {
            ins = json_string_encode(dep.name) + ":" +
                  dep_value_text(dep, false);
        }
        out = t.substr(0, deps_open + 1) + ins + t.substr(deps_open + 1);
        return true;
    }

    // Non-empty: the member appends after the last one, in the object's own
    // style (the first member's colon gap) and indent (the last member's
    // line).
    const bool pretty = deps_members[0].colon_gap > 0;
    const std::string indent = line_indent(t, deps_members.back().key_start);
    std::string ins = pretty ? ",\n" + indent : std::string(",");
    ins += json_string_encode(dep.name);
    ins += pretty ? ": " : ":";
    ins += dep_value_text(dep, pretty);
    const size_t ins_at = deps_members.back().value_end;
    out = t.substr(0, ins_at) + ins + t.substr(ins_at);
    return true;
}

// `vcpm add <name>[@<spec>] [--git <url> [--tag <t> | --rev <r>]]
// [--path <dir>] [vcpm.json]` — THE DEPENDENCY MUTATOR.
//
// THE PRE-CHECK runs BEFORE any byte lands: the licensePolicy evaluates the
// new dep's evidence (the installed port / the native package / honest
// NOASSERTION — the SAME channels and failure modes as the gate), and a
// violation dies with ZERO disk mutation. THE SELF-CHECK guards the write:
// the mutated text must re-parse, re-validate, AND carry the new dep.
//
// THE LOCK IS INSTALL'S JURISDICTION — add declares; the lock records what
// RESOLVED (a version from vcpkg's status file, a rev from git rev-parse),
// and an unresolved version is a fabrication the honor law forbids.
int cmd_add(int argc, char** argv) {
    std::string git_url, tag, rev, path_dir, registry, package;
    std::string scope;    // V23-R11: the open-vocabulary scope
    bool dev_flag = false; // V23-R11: --dev IS --scope dev
    std::vector<std::string> positional;
    const auto require_value = [](const std::string& flag,
                                  const std::string& v) {
        if (v.empty()) {
            std::fprintf(stderr,
                         "vcpm: error: flag '%s' requires a non-empty value\n",
                         flag.c_str());
            return false;
        }
        return true;
    };
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--git" || a == "--tag" || a == "--rev" || a == "--path" ||
            a == "--registry" || a == "--package" || a == "--scope") {
            if (i + 1 >= argc) {
                std::fprintf(stderr,
                             "vcpm: error: flag '%s' requires a value\n",
                             a.c_str());
                return 1;
            }
            std::string& into = (a == "--git")        ? git_url
                                : (a == "--tag")      ? tag
                                : (a == "--rev")      ? rev
                                : (a == "--path")     ? path_dir
                                : (a == "--registry") ? registry
                                : (a == "--package")  ? package
                                                      : scope;
            into = argv[++i];
            if (!require_value(a, into)) return 1;
        } else if (a == "--dev") {
            // V23-R11: --dev IS --scope dev (the Commander's stone tablet).
            dev_flag = true;
        } else if (a.rfind("--git=", 0) == 0) {
            git_url = a.substr(6);
            if (!require_value("--git", git_url)) return 1;
        } else if (a.rfind("--tag=", 0) == 0) {
            tag = a.substr(6);
            if (!require_value("--tag", tag)) return 1;
        } else if (a.rfind("--rev=", 0) == 0) {
            rev = a.substr(6);
            if (!require_value("--rev", rev)) return 1;
        } else if (a.rfind("--path=", 0) == 0) {
            path_dir = a.substr(7);
            if (!require_value("--path", path_dir)) return 1;
        } else if (a.rfind("--registry=", 0) == 0) {
            registry = a.substr(11);
            if (!require_value("--registry", registry)) return 1;
        } else if (a.rfind("--package=", 0) == 0) {
            package = a.substr(10);
            if (!require_value("--package", package)) return 1;
        } else if (a.rfind("--scope=", 0) == 0) {
            scope = a.substr(8);
            if (!require_value("--scope", scope)) return 1;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        } else {
            positional.push_back(a);
        }
    }
    // V23-R11: --dev and --scope name ONE scope — the two together die.
    if (dev_flag && !scope.empty()) {
        std::fputs("vcpm: error: --dev and --scope name ONE scope — --dev IS "
                   "--scope dev\n",
                   stderr);
        return 1;
    }
    if (dev_flag) scope = "dev";
    if (positional.empty()) {
        std::fputs("vcpm: error: 'vcpm add' requires a dependency name "
                   "(vcpm add <name>[@<spec>])\n",
                   stderr);
        return 1;
    }
    if (positional.size() > 2) {
        std::fputs("vcpm: error: 'vcpm add' takes one dependency and at most "
                   "one manifest path\n",
                   stderr);
        return 1;
    }
    const std::string manifest = positional.size() == 2
                                     ? positional[1]
                                     : std::string("vcpm.json");
    // The dep spec: name[@spec] — the FIRST '@' splits (a name cannot contain
    // one; the boundary is the spec's own).
    const std::string dep_arg = positional[0];
    const size_t at = dep_arg.find('@');
    const std::string name = dep_arg.substr(0, at);
    const std::string spec =
        at == std::string::npos ? std::string() : dep_arg.substr(at + 1);
    if (name.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: dependency '%s' has an empty name\n",
                     dep_arg.c_str());
        return 1;
    }
    if (at != std::string::npos && spec.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: dependency '%s' has an empty version spec\n",
                     dep_arg.c_str());
        return 1;
    }

    // THE SOURCE LAW's CLI adjudication — the schema's own combination laws,
    // enforced BEFORE any write (a contradiction dies here, not in the
    // manifest).
    if (!git_url.empty() && !path_dir.empty()) {
        std::fputs("vcpm: error: --git and --path name ONE source — a dep "
                   "cannot have both\n",
                   stderr);
        return 1;
    }
    // V23-R10: the ONE-source law extends to the registry channel.
    if (!registry.empty() && (!git_url.empty() || !path_dir.empty())) {
        std::fputs("vcpm: error: --registry and --git/--path name ONE source "
                   "— a dep cannot have both\n",
                   stderr);
        return 1;
    }
    if (!package.empty() && registry.empty()) {
        std::fputs("vcpm: error: --package requires --registry (the \"package\" "
                   "field names a package IN a declared registry)\n",
                   stderr);
        return 1;
    }
    if (!registry.empty() && package.empty()) {
        std::fputs("vcpm: error: --registry requires --package (a registry "
                   "source names what to fetch)\n",
                   stderr);
        return 1;
    }
    if ((!tag.empty() || !rev.empty()) && git_url.empty()) {
        std::fputs("vcpm: error: --tag/--rev require --git\n", stderr);
        return 1;
    }
    if (!tag.empty() && !rev.empty()) {
        std::fputs("vcpm: error: \"tag\" and \"rev\" are contradictory pins — "
                   "one source, one pin\n",
                   stderr);
        return 1;
    }
    if (!spec.empty() &&
        (!git_url.empty() || !path_dir.empty() || !registry.empty())) {
        std::fprintf(stderr,
                     "vcpm: error: '%s' — a version spec belongs to the vcpkg "
                     "channel; --git/--path/--registry deps are pinned, not "
                     "spec'd\n",
                     dep_arg.c_str());
        return 1;
    }

    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string original = ss.str();
    const auto vr = vcpm::manifest::validate(original, manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const auto& model = vr.manifest;

    if (model.deps.count(name)) {
        std::fprintf(stderr,
                     "vcpm: error: dep \"%s\" is already declared\n",
                     name.c_str());
        return 1;
    }

    // V23-R10: the registry must be DECLARED (V13's root-level law — a dep
    // references the registry table, it does not fabricate it). An
    // undeclared registry dies HERE with a clear message, before any
    // mutation — not as the self-check's internal error.
    if (!registry.empty() && !model.registries.count(registry)) {
        std::fprintf(stderr,
                     "vcpm: error: registry \"%s\" is not declared (declare "
                     "it in the top-level \"registries\" block)\n",
                     registry.c_str());
        return 1;
    }

    // THE PRE-CHECK: the policy evaluates the NEW dep's evidence before any
    // byte lands — the SAME channels (installed port / native package /
    // honest NOASSERTION) and the SAME failure modes as the gate.
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    vcpm::licenses::evidence ev;
    ev.license = "NOASSERTION";
    ev.source = "none";
    if (!git_url.empty()) {
        // The git channel: the clone at .dependencies/vcpm/<name> (when one
        // exists — a fresh add has no clone, and NOASSERTION is honest).
        ev = vcpm::licenses::from_native_package(deps_dir / "vcpm" / name,
                                                 name);
    } else if (!path_dir.empty()) {
        // The native (path) channel: the package's own vcpm.json / LICENSE.
        ev = vcpm::licenses::from_native_package(fs::path(root_s) / path_dir,
                                                 name);
    } else if (!registry.empty()) {
        // V23-R10: the registry channel has NO installed evidence at add
        // time — the honest NOASSERTION stands (the pre-check's lenient/
        // strict law rides on it).
    } else {
        // The vcpkg channel: the installed port's SPDX conclusion (when one
        // exists — exactly one triplet, the same rule as the SBOM CLI).
        const auto triplets = scan_triplets((deps_dir / "installed").string());
        if (triplets.size() == 1)
            ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir,
                                                           triplets[0], name);
    }
    {
        // V23-R12: the pre-check's graph is the MINIMAL provenance — the root
        // and the dep being added (no transitive closure; `add` declares a
        // single dep, and its pre-check judges THAT dep's license).
        prov_graph graph;
        graph.root = model.name;
        prov_node root_node;
        root_node.deps.push_back(name);
        graph.nodes[model.name] = root_node;
        prov_node n;
        n.license = ev.license;
        n.scope = scope; // V23-R11: the exemption reaches the pre-check
        graph.nodes[name] = n;
        const std::string violation = license_policy_violation(graph, model);
        if (!violation.empty()) {
            std::fprintf(stderr,
                         "vcpm: error: license policy violation: %s\n",
                         violation.c_str());
            return 1;
        }
    }

    // Mutate, then THE SELF-CHECK: the mutated text must re-parse,
    // re-validate, AND carry the new dep. A mutation that breaks the schema
    // (or lands the member nowhere) dies HERE — zero disk mutation.
    new_dep dep;
    dep.name = name;
    dep.spec = spec;
    dep.git = git_url;
    dep.pin = !tag.empty() ? tag : rev;
    dep.pin_is_tag = !tag.empty();
    dep.path = path_dir;
    dep.registry = registry;
    dep.package = package;
    dep.scope = scope; // V23-R11

    std::string mutated;
    std::string err;
    if (!mutate_manifest_add(original, dep, mutated, err)) {
        std::fprintf(stderr, "vcpm: error: %s\n", err.c_str());
        return 1;
    }
    const auto vr2 = vcpm::manifest::validate(mutated, manifest);
    if (!vr2.ok || !vr2.manifest.deps.count(name)) {
        std::fputs("vcpm: error: internal: the mutation did not produce a "
                   "valid manifest carrying the new dep — nothing written\n",
                   stderr);
        if (!vr2.ok) print_diagnostics(manifest, vr2.errors);
        return 1;
    }

    std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "vcpm: error: cannot write '%s'\n",
                     manifest.c_str());
        return 1;
    }
    out << mutated;
    if (!out) {
        std::fprintf(stderr, "vcpm: error: write failed for '%s'\n",
                     manifest.c_str());
        return 1;
    }

    // The success rides the dep's own words.
    std::string desc = name;
    if (!git_url.empty()) {
        desc += " from git " + git_url;
        if (!tag.empty())
            desc += " (tag " + tag + ")";
        else if (!rev.empty())
            desc += " (rev " + rev + ")";
    } else if (!path_dir.empty()) {
        desc += " from path " + path_dir;
    } else if (!registry.empty()) {
        desc += " from registry " + registry + " (package " + package + ")";
    } else if (!spec.empty()) {
        desc += "@" + spec;
    }
    if (!scope.empty())
        desc += " (scope " + scope + ")"; // V23-R11
    std::printf("vcpm: added %s to %s\n", desc.c_str(), manifest.c_str());
    return 0;
}

// --- V23-R9: the `vcpm remove` mutator -------------------------------------

// THE EXCISION LAW: the member's byte range rides out — its separating comma
// and the whitespace that would dangle — and every OTHER byte is preserved.
//   - the ONLY member: the object's entire inner span rides out — `{}`;
//   - the FIRST member (of two or more): [key_start, next key_start) — the
//     comma after it + the whitespace up to the next member ride out;
//   - otherwise: [previous value's end, this value's end) — the comma BEFORE
//     it + the whitespace + the member ride out.
// Returns false (with an honest err) when the scan cannot place the excision;
// the caller then dies with ZERO disk mutation.
bool mutate_manifest_remove(const std::string& t, const std::string& name,
                            std::string& out, std::string& err) {
    // The root object: the first non-whitespace byte must be '{'.
    size_t p = 0;
    while (p < t.size() &&
           (t[p] == ' ' || t[p] == '\t' || t[p] == '\n' || t[p] == '\r'))
        ++p;
    if (p >= t.size() || t[p] != '{') {
        err = "manifest root is not a JSON object";
        return false;
    }
    std::vector<raw_member> root_members;
    size_t root_close = 0;
    if (!scan_object_members(t, p, root_members, root_close)) {
        err = "manifest root object failed to scan (internal)";
        return false;
    }
    if (root_close >= t.size() || t[root_close] != '}') {
        err = "root object scan disagrees with the text (internal)";
        return false;
    }

    // The deps member (the DECODED key).
    const raw_member* deps_m = nullptr;
    for (const auto& m : root_members)
        if (m.key == "deps") {
            deps_m = &m;
            break;
        }
    if (deps_m == nullptr) {
        err = "the manifest has no deps field (internal)";
        return false;
    }

    // Scan the deps object.
    std::vector<raw_member> deps_members;
    size_t deps_close = 0;
    const size_t deps_open = deps_m->value_start;
    if (deps_open >= t.size() || t[deps_open] != '{') {
        err = "the deps field is not a JSON object (internal)";
        return false;
    }
    if (!scan_object_members(t, deps_open, deps_members, deps_close)) {
        err = "the deps object failed to scan (internal)";
        return false;
    }
    if (deps_close >= t.size() || t[deps_close] != '}') {
        err = "deps object scan disagrees with the text (internal)";
        return false;
    }

    // Find the member to remove (the DECODED key).
    size_t idx = std::string::npos;
    for (size_t i = 0; i < deps_members.size(); ++i)
        if (deps_members[i].key == name) {
            idx = i;
            break;
        }
    if (idx == std::string::npos) {
        err = "the deps object does not carry \"" + name + "\" (internal)";
        return false;
    }

    size_t exc_b, exc_e; // the byte range to excise
    if (deps_members.size() == 1) {
        // The ONLY member: the object's entire inner span rides out — {}.
        exc_b = deps_open + 1;
        exc_e = deps_close;
    } else if (idx == 0) {
        // The FIRST member (of two or more): the comma after it + the
        // whitespace up to the next member's key ride out.
        exc_b = deps_members[0].key_start;
        exc_e = deps_members[1].key_start;
    } else {
        // Not the first: the comma BEFORE it + the whitespace + the member
        // ride out (the previous value's end connects to what follows).
        exc_b = deps_members[idx - 1].value_end;
        exc_e = deps_members[idx].value_end;
    }
    out = t.substr(0, exc_b) + t.substr(exc_e);
    return true;
}

// `vcpm remove <name> [vcpm.json]` — THE DEPENDENCY MUTATOR'S TWIN.
//
// THE SELF-CHECK: the mutated text must re-parse, re-validate, AND no longer
// carry the dep — or nothing is written. THE LOCK IS INSTALL'S JURISDICTION:
// a stale pin for a removed dep dies at the next install (which regenerates
// the lock from the manifest) — add's twin law.
int cmd_remove(int argc, char** argv) {
    std::vector<std::string> positional;
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        }
        positional.push_back(a);
    }
    if (positional.empty()) {
        std::fputs("vcpm: error: 'vcpm remove' requires a dependency name "
                   "(vcpm remove <name>)\n",
                   stderr);
        return 1;
    }
    if (positional.size() > 2) {
        std::fputs("vcpm: error: 'vcpm remove' takes one dependency and at "
                   "most one manifest path\n",
                   stderr);
        return 1;
    }
    const std::string name = positional[0];
    if (name.empty()) {
        std::fputs("vcpm: error: 'vcpm remove' requires a non-empty "
                   "dependency name\n",
                   stderr);
        return 1;
    }
    const std::string manifest = positional.size() == 2
                                     ? positional[1]
                                     : std::string("vcpm.json");

    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string original = ss.str();
    const auto vr = vcpm::manifest::validate(original, manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const auto& model = vr.manifest;

    if (!model.deps.count(name)) {
        std::fprintf(stderr, "vcpm: error: dep \"%s\" is not declared\n",
                     name.c_str());
        return 1;
    }

    std::string mutated;
    std::string err;
    if (!mutate_manifest_remove(original, name, mutated, err)) {
        std::fprintf(stderr, "vcpm: error: %s\n", err.c_str());
        return 1;
    }
    // THE SELF-CHECK: the mutated text must re-parse, re-validate, AND no
    // longer carry the dep. A mutation that breaks the schema (or leaves the
    // dep behind) dies HERE — zero disk mutation.
    const auto vr2 = vcpm::manifest::validate(mutated, manifest);
    if (!vr2.ok || vr2.manifest.deps.count(name)) {
        std::fputs("vcpm: error: internal: the mutation did not produce a "
                   "valid manifest without the dep — nothing written\n",
                   stderr);
        if (!vr2.ok) print_diagnostics(manifest, vr2.errors);
        return 1;
    }

    std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "vcpm: error: cannot write '%s'\n",
                     manifest.c_str());
        return 1;
    }
    out << mutated;
    if (!out) {
        std::fprintf(stderr, "vcpm: error: write failed for '%s'\n",
                     manifest.c_str());
        return 1;
    }

    std::printf("vcpm: removed %s from %s\n", name.c_str(),
                manifest.c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    // V16-R1: --system-deps — the distro-mode switch, stripped BEFORE verb
    // dispatch (the target axis's strip-first law, one octave up): every
    // verb that generates a build graph rides ONE law. owned/kept OUTLIVE
    // the strip: argv points into owned for the whole of main.
    std::vector<std::string> owned;
    owned.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--system-deps") {
            g_system_deps = true;
            continue;
        }
        if (a == "--respect-env") {
            g_respect_env = true;
            continue;
        }
        if (a == "--offline") {
            g_offline = true;
            continue;
        }
        if (a == "--sanitize" || a.rfind("--sanitize=", 0) == 0) {
            std::string v;
            if (a.rfind("--sanitize=", 0) == 0) {
                v = a.substr(11);
            } else {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--sanitize' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                v = argv[++i];
            }
            if (v.empty()) {
                std::fputs("vcpm: error: flag '--sanitize' requires a"
                           " value\n",
                           stderr);
                return 1;
            }
            // THE CLOSED SET, validated at strip time: the spec's own words
            // (asan|ubsan|tsan). An unknown member dies HERE, naming it —
            // never a mystery flag surfacing at link time.
            size_t pos = 0;
            bool ok = true;
            while (pos <= v.size()) {
                const size_t comma = v.find(',', pos);
                const std::string member =
                    v.substr(pos, comma == std::string::npos
                                      ? std::string::npos
                                      : comma - pos);
                if (member != "asan" && member != "ubsan" &&
                    member != "tsan") {
                    std::fprintf(stderr,
                                 "vcpm: error: unknown sanitizer \"%s\" (the"
                                 " closed set: asan, ubsan, tsan)\n",
                                 member.c_str());
                    ok = false;
                    break;
                }
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
            if (!ok) return 1;
            g_sanitize = v;
            continue;
        }
        // V17-R6: the per-invocation build flags — boolean, no value (the
        // --respect-env / --offline shape). Stripped HERE, before verb
        // dispatch: every verb that generates a graph rides ONE law.
        if (a == "--lto") {
            g_lto = true;
            continue;
        }
        if (a == "--coverage") {
            g_coverage = true;
            continue;
        }
        if (a == "--lint") {
            g_lint = true;
            continue;
        }
        if (a == "--vendor-dir" || a.rfind("--vendor-dir=", 0) == 0) {
            std::string v;
            if (a.rfind("--vendor-dir=", 0) == 0) {
                v = a.substr(13);
            } else {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--vendor-dir' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                v = argv[++i];
            }
            if (v.empty()) {
                std::fputs("vcpm: error: flag '--vendor-dir' requires a"
                           " value\n",
                           stderr);
                return 1;
            }
            g_vendor_dir = v;
            continue;
        }
        owned.push_back(std::move(a));
    }
    // V16-R4: the pairing law — a vendor dir means NOTHING online (the
    // online channel ignores it, and a silent ignore is a lie). --offline
    // alone IS legal (vcpm test --offline): the death names the pairing
    // only when a git dep actually needs a vendored source.
    if (!g_vendor_dir.empty() && !g_offline) {
        std::fputs("vcpm: error: flag '--vendor-dir' needs '--offline'\n",
                   stderr);
        return 1;
    }
    // V16-R2: the AMBIENT TWIN — VCPM_DISTRO_MODE=1 is the switch without
    // the flag: sandboxed buildds cannot rewrite argv, but they own the env.
    if (const char* dm = std::getenv("VCPM_DISTRO_MODE");
        dm != nullptr && std::string(dm) == "1")
        g_respect_env = true;
    std::vector<char*> kept;
    kept.reserve(owned.size());
    for (auto& a : owned) kept.push_back(a.data());
    argc = static_cast<int>(kept.size());
    argv = kept.data();
    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    const std::string_view verb = argv[1];
    if (verb == "--help" || verb == "-h") {
        usage(stdout);
        return 0;
    }
    if (verb == "--version") {
        std::printf("vcpm %s\n", k_version);
        return 0;
    }
    if (verb == "init") return cmd_init(argc - 2, argv + 2);
    if (verb == "package") return cmd_package(argc - 2, argv + 2);
    if (verb == "validate") return cmd_validate(argc - 2, argv + 2);
    if (verb == "install") return cmd_install(argc - 2, argv + 2);
    if (verb == "uninstall") return cmd_uninstall(argc - 2, argv + 2);
    if (verb == "doctor") return cmd_doctor(argc - 2, argv + 2);
    if (verb == "config") return cmd_config(argc - 2, argv + 2);
    if (verb == "compdb") return cmd_compdb(argc - 2, argv + 2);
    if (verb == "export") return cmd_export(argc - 2, argv + 2);
    if (verb == "sbom") return cmd_sbom(argc - 2, argv + 2);
    if (verb == "add") return cmd_add(argc - 2, argv + 2);
    if (verb == "remove") return cmd_remove(argc - 2, argv + 2);
    // The hidden easter-egg verb — never rides usage() until someone
    // goes looking (that is the egg's whole job).
    if (verb == "colors") return cmd_colors(argc - 2, argv + 2);
    if (verb == "build") return execute(argc - 2, argv + 2, nullptr, false);
    if (verb == "test") return cmd_test(argc - 2, argv + 2);
    if (verb == "run") {
        // V9: the disambiguation law (same rule as `vcpm test`): a file
        // argument IS the manifest path; a non-file argument is a script
        // NAME — `vcpm run <name>` runs any declared script (npm's `npm run`
        // lineage). Built-in verbs always win over same-named scripts; this
        // is the universal escape hatch that reaches every declared one.
        const int rargc = argc - 2;
        char** rargv = argv + 2;
        if (rargc >= 1) {
            std::error_code ec;
            if (!fs::is_regular_file(rargv[0], ec))
                return execute(0, nullptr, rargv[0], false);
        }
        return execute(rargc, rargv, "start", false);
    }
    std::fprintf(stderr, "vcpm: unknown command '%s'\n", argv[1]);
    usage(stderr);
    return 1;
}