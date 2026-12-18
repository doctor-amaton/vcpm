// tests/test_v13_registries.cpp — V13: external vcpm packages & custom registries
//
// The laws pinned here, each a claim the implementation must honor:
//   1. POLYMORPHIC DEPS — a deps value is EITHER a string (vcpkg version
//      spec; the V3/V10 channel, unchanged) OR an object naming a SOURCE:
//      {"path": "..."} (a sibling vcpm package, linked in-place),
//      {"git": "...", "tag"|"rev": "..."} (a Git package; neither pin =
//      HEAD tracking, locked by vcpm.lock; BOTH pins = contradictory,
//      dies), or {"registry": "<declared>", "package": "...", "tag"|"rev":
//      optional}. Kinds are mutually exclusive: mixing path+git, path+
//      registry, ... dies at parse time. libs/features remain the no-pkg-
//      config channel and combine ONLY with the vcpkg channel (no source).
//   2. CAMELCASE LAW — multi-word keys camelCase schema-wide (here: every
//      member happens to be single-word; the law still governs the wire).
//   3. REGISTRIES — top-level closed map name → {kind, ...}; kind "vcpm-
//      git" requires url; kind "vcpkg" requires repository (baseline and
//      packages optional). Unknown kind / unknown member dies at parse
//      time. A dep naming an UNDECLARED registry dies at parse time,
//      naming the registry.
//   4. TOTAL PARSER — every bad shape above dies with a positional
//      diagnostic, never a throw, never a silent accept.
//   5. A REGISTRY DEP NAMES A PACKAGE (V13-R3) — {"registry": ...,
//      "package": ...}: the package member is REQUIRED at parse time (an
//      address with no destination is dead). tag/rev is GIT's domain: on a
//      vcpkg-kind registry dep it dies at parse time (the vcpkg channel pins
//      VERSIONS, not commits — a silent drop would be the silent-failure
//      class); on a vcpm-git registry dep it is the R2 pin hierarchy.
//   6. FORWARDED, NOT VANISHED (V13-R3, end-to-end below) —
//      a. vcpm-git registries COMPOSE: base url (trailing slashes stripped)
//         + "/" + package name; the dep is rewritten IN PLACE to git kind, so
//         R2's clone/pin-hierarchy/lock-evidence/lowering applies unchanged.
//         The lock's evidence url is the composed url; the lock key is the
//         manifest key.
//      b. vcpkg-kind registries forward the package name as a BARE dep into
//         the vcpkg channel, RENAMING the manifest key to the package name.
//         Two deps forwarding to the same package die honestly.
//      c. ROOT-LEVEL ONLY — V21 supersedes V13's scope law: transitive
//         registry deps now RESOLVE through the ROOT's registry table
//         (pinned in test_v21_transitive_graph). What STAYS: registries are
//         a root-level jurisdiction — a dependency manifest declaring its
//         own registries block dies at PARSE time (pinned below).
//      Spec RESOLUTION (^ / ~ / >= / conjunctions against the version DB) is
//      pinned in test_v10_lockfile.cpp — the version-DB law, cross-referenced
//      here, not duplicated.
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

static int ok_count = 0;

// validate() must ACCEPT the manifest (zero diagnostics).
static void accept(const std::string& text, const std::string& claim) {
    const auto vr = vcpm::manifest::validate(text, "vcpm.json");
    if (vr.ok) {
        CHECK(true);
        return;
    }
    CHECK_MSG(false, "accepted: " + claim + " — got: " +
                         (vr.errors.empty() ? std::string("<none>")
                                            : vr.errors[0].message));
}

// validate() must REJECT the manifest, and the first diagnostic must contain
// every needle.
static void reject(const std::string& text, const std::vector<std::string>& needles,
                   const std::string& claim) {
    const auto vr = vcpm::manifest::validate(text, "vcpm.json");
    if (vr.ok) {
        CHECK_MSG(false, "rejected: " + claim + " — but it was ACCEPTED");
        return;
    }
    bool needles_ok = true;
    for (const auto& n : needles) {
        bool found = false;
        for (const auto& e : vr.errors)
            if (e.message.find(n) != std::string::npos) found = true;
        if (!found) needles_ok = false;
    }
    CHECK_MSG(needles_ok, "rejected: " + claim + " — diagnostic missing a "
                              "needle; got: " +
                              (vr.errors.empty() ? std::string("<none>")
                                                 : vr.errors[0].message));
}

static std::string wrap_deps(const std::string& deps_json) {
    return std::string(R"({
  "name": "v13proj",
  "std": "c++20",
  "targets": {"tiny": {"type": "app", "src": ["src/app.cpp"]}},
  "deps": )" + deps_json + "\n}");
}

static std::string wrap_full(const std::string& deps_json,
                             const std::string& registries_json) {
    return std::string(R"({
  "name": "v13proj",
  "std": "c++20",
  "targets": {"tiny": {"type": "app", "src": ["src/app.cpp"]}},
  "deps": )" + deps_json + ",\n  \"registries\": " + registries_json + "\n}");
}

// ---------------------------------------------------------------------------
// 1. POLYMORPHIC DEPS — the accepted shapes
// ---------------------------------------------------------------------------

static void test_dep_string_channel_unchanged() {
    // Regression law: the V3/V10 wire shapes still parse.
    accept(wrap_deps(R"({"fmt": ">=10.2.0", "zlib": "*", "yoga": {"libs": ["yogacore"]}})"),
           "string + libs-channel deps");
    accept(wrap_deps("{}"), "empty deps");
}

static void test_path_dep_accepted() {
    accept(wrap_deps(R"({"diesel-math": {"path": "../diesel-math"}})"),
           "path dep, relative");
    accept(wrap_deps(R"({"diesel-math": {"path": "/opt/abs/diesel-math"}})"),
           "path dep, absolute");
}

static void test_git_dep_accepted() {
    accept(wrap_deps(R"({"vcpm-net": {"git": "https://github.com/example/vcpm-net.git", "tag": "v0.4.1"}})"),
           "git dep + tag");
    accept(wrap_deps(R"({"vcpm-net": {"git": "https://github.com/example/vcpm-net.git", "rev": "a1b2c3d"}})"),
           "git dep + rev");
    // Neither pin: HEAD tracking — legal, the LOCKFILE (V10-R2) is what
    // makes it reproducible, not the manifest.
    accept(wrap_deps(R"({"vcpm-net": {"git": "https://github.com/example/vcpm-net.git"}})"),
           "git dep, no pin (HEAD tracking, lock-pinned)");
}

static void test_registry_dep_accepted() {
    const std::string reg = R"({"corp-git": {"kind": "vcpm-git", "url": "https://git.corp.internal/cpp/"}})";
    accept(wrap_full(R"({"corp-telemetry": {"registry": "corp-git", "package": "telemetry-cpp", "rev": "a1b2c3d"}})", reg),
           "registry dep, declared");
    // Pin optional on the registry channel.
    accept(wrap_full(R"({"corp-telemetry": {"registry": "corp-git", "package": "telemetry-cpp"}})", reg),
           "registry dep, no pin");
}

// ---------------------------------------------------------------------------
// 2. POLYMORPHIC DEPS — the rejected shapes (closed schema, total parser)
// ---------------------------------------------------------------------------

static void test_dep_rejections() {
    reject(wrap_deps(R"({"x": {"path": "../x", "git": "https://e/x.git"}})"),
           {"path", "git"}, "mixed kinds path+git");
    reject(wrap_deps(R"({"x": {"git": "https://e/x.git", "tag": "v1", "rev": "abc"}})"),
           {"tag", "rev"}, "git with BOTH tag and rev");
    reject(wrap_deps(R"({"x": {"path": "../x", "bogus": 1}})"),
           {"unknown field", "bogus"}, "unknown member in path dep");
    reject(wrap_deps(R"({"x": {"registry": "corp-git", "package": "p", "path": "../x"}})"),
           {"registry"}, "registry+path mixed");
    reject(wrap_deps(R"({"x": {"path": 42}})"), {"path"}, "non-string path");
    reject(wrap_deps(R"({"x": {"git": ""}})"), {"git"}, "empty git url");
    reject(wrap_deps(R"({"x": {"path": ""}})"), {"path"}, "empty path");
    // libs/features ride the vcpkg channel ONLY — combining them with a
    // source kind is a contradictory intent, dead at parse time.
    reject(wrap_deps(R"({"x": {"path": "../x", "libs": ["y"]}})"),
           {"libs"}, "libs combined with path");
    reject(wrap_deps(R"({"x": {"git": "https://e/x.git", "features": ["y"]}})"),
           {"features"}, "features combined with git");
    // The regression channel still rejects its own closed members.
    reject(wrap_deps(R"({"x": {"libz": ["y"]}})"), {"unknown field"},
           "misspelled libs (camelCase law holds)");
}

// ---------------------------------------------------------------------------
// 3. REGISTRIES — top-level closed map
// ---------------------------------------------------------------------------

static void test_registry_block() {
    // Both kinds, full shape: accepted.
    accept(R"({
  "name": "v13proj",
  "registries": {
    "corp-git": {"kind": "vcpm-git", "url": "https://git.corp.internal/cpp/"},
    "corp-vcpkg": {"kind": "vcpkg", "repository": "https://git.corp.internal/vcpkg-registry.git", "baseline": "9f8e7d6", "packages": ["corp-*"]}
  }
})", "full registries block");
    // Empty registries: nothing declared, nothing to validate.
    accept(R"({"name": "v13proj", "registries": {}})", "empty registries");
    // Absent registries: the common case, unchanged.
    accept(R"({"name": "v13proj"})", "absent registries");

    reject(R"({"name": "v13proj", "registries": {"c": {"kind": "npm", "url": "https://e/"}}})",
           {"kind"}, "unknown registry kind");
    reject(R"({"name": "v13proj", "registries": {"c": {"kind": "vcpm-git", "url": "https://e/", "bogus": 1}}})",
           {"unknown field", "bogus"}, "unknown member in registry entry");
    reject(R"({"name": "v13proj", "registries": {"c": {"kind": "vcpm-git"}}})",
           {"url"}, "vcpm-git registry without url");
    reject(R"({"name": "v13proj", "registries": {"c": {"kind": "vcpkg"}}})",
           {"repository"}, "vcpkg registry without repository");
    reject(R"({"name": "v13proj", "registries": []})", {"registries"},
           "registries not an object");
    reject(R"({"name": "v13proj", "registries": {"c": {"kind": "vcpkg", "repository": "https://e/", "packages": "corp-*"}}})",
           {"packages"}, "packages not an array");
    // A dep naming an UNDECLARED registry dies at parse time, naming it.
    reject(wrap_deps(R"({"x": {"registry": "ghost-reg", "package": "p"}})"),
           {"ghost-reg"}, "dep referencing undeclared registry");
}

// ---------------------------------------------------------------------------
// 4. A registry dep names a package; tag/rev is git's domain (V13-R3)
// ---------------------------------------------------------------------------

static void test_registry_dep_requires_package() {
    // A registry dep without "package" is an address with no destination:
    // dead at parse time, naming the missing member. Both kinds demand it —
    // forwarding needs a destination name.
    const std::string gitreg =
        R"({"corp-git": {"kind": "vcpm-git", "url": "https://git.corp.internal/cpp/"}})";
    reject(wrap_full(R"({"corp-telemetry": {"registry": "corp-git"}})", gitreg),
           {"package"}, "registry dep without a package");
    const std::string vcpkreg = R"({"corp-vcpkg": {"kind": "vcpkg", "repository": "https://git.corp.internal/reg.git"}})";
    reject(wrap_full(R"({"x": {"registry": "corp-vcpkg"}})", vcpkreg),
           {"package"}, "vcpkg registry dep without a package");
    // The complete form still rides (regression: law 1 unchanged).
    accept(wrap_full(R"({"corp-telemetry": {"registry": "corp-git", "package": "telemetry-cpp"}})",
                     gitreg),
           "registry dep with a package");
}

static void test_tag_rev_on_vcpkg_kind_dies() {
    // The vcpkg channel pins VERSIONS, not commits: a tag/rev on a vcpkg-kind
    // registry dep is a contradictory intent, dead at parse time (the
    // silent-drop alternative is the silent-failure class).
    const std::string vcpkreg = R"({"corp-vcpkg": {"kind": "vcpkg", "repository": "https://git.corp.internal/reg.git", "baseline": "9f8e7d6"}})";
    reject(wrap_full(R"({"x": {"registry": "corp-vcpkg", "package": "p", "tag": "v1"}})", vcpkreg),
           {"tag"}, "tag on a vcpkg-kind registry dep");
    reject(wrap_full(R"({"x": {"registry": "corp-vcpkg", "package": "p", "rev": "a1b2c3d"}})", vcpkreg),
           {"rev"}, "rev on a vcpkg-kind registry dep");
    // The vcpm-git kind keeps its pins — git's pin hierarchy is git's domain.
    const std::string gitreg =
        R"({"corp-git": {"kind": "vcpm-git", "url": "https://git.corp.internal/cpp/"}})";
    accept(wrap_full(R"({"x": {"registry": "corp-git", "package": "p", "tag": "v1"}})", gitreg),
           "tag on a vcpm-git registry dep");
    accept(wrap_full(R"({"x": {"registry": "corp-git", "package": "p", "rev": "a1b2c3d"}})", gitreg),
           "rev on a vcpm-git registry dep");
}

// ---------------------------------------------------------------------------
// 5. The unknown-top-level-fields diagnostic now offers "registries"
// ---------------------------------------------------------------------------

static void test_unknown_top_level_lists_registries() {
    reject(R"({"name": "v13proj", "bogusTop": 1})",
           {"registries"}, "top-level diagnostic lists registries");
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 6. END-TO-END: the forwarding laws (V13-R3)
// ---------------------------------------------------------------------------
//
// The laws above are schema claims; these are resolution claims: what
// `vcpm install` actually does with a declared registry. Local git fixtures
// via file:// need no network — git is the transport (the R2 idiom).

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])

struct proc_result {
    int code;
    std::string out; // stdout+stderr merged
};

static proc_result run(const std::string& cmdline) {
    std::string full = cmdline + " 2>&1";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return {-1, "<popen failed>"};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    return {code, out};
}

// Run git against a directory; identity flags keep the fixture commits
// hermetic (no ~/.gitconfig dependence).
static std::string gitx(const std::string& dir, const std::string& args) {
    const std::string cmd =
        "git -c user.name=vcpm-test -c user.email=test@vcpm.invalid -C '" +
        dir + "' " + args + " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "<popen failed>";
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' ||
                     s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                     s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

static std::string git_sha(const std::string& dir) {
    return trim(gitx(dir, "rev-parse HEAD"));
}

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string read_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v13reg-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    for (size_t i = 0; i < sizeof(tmpl) - 1; ++i) buf[i] = tmpl[i];
    buf[sizeof(tmpl) - 1] = '\0';
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// Total lock accessors (the git-deps suite idiom): the lock's git-channel
// evidence, or {"", ""} when absent/unparseable; the vcpkg-channel version,
// or "" when absent. A test must never throw — the RED state is exactly
// where these are empty.
static std::pair<std::string, std::string> lock_git_entry(const std::string& root,
                                                          const std::string& name) {
    const auto lr =
        vcpm::lockfile::parse(read_bytes(fs::path(root) / "vcpm.lock"));
    if (!lr.ok) return {"", ""};
    auto it = lr.value.git.find(name);
    if (it == lr.value.git.end()) return {"", ""};
    return {it->second.url, it->second.rev};
}

static std::string lock_dep_version(const std::string& root,
                                     const std::string& name) {
    const auto lr =
        vcpm::lockfile::parse(read_bytes(fs::path(root) / "vcpm.lock"));
    if (!lr.ok) return "";
    auto it = lr.value.deps.find(name);
    if (it == lr.value.deps.end()) return "";
    return it->second;
}

// The fake-vcpkg shim (slim sibling of the V10 one): copies the generated
// vcpkg.json out of the cwd (the wire oracle) and fabricates the status file
// claiming fakelib 1.2.3 installed (the lock's evidence, verbatim from the
// shim — the same lie reality tells).
static const char* k_shim_script = R"SHIM(#!/bin/bash
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
mkdir -p "$rec"
if [ -f vcpkg.json ]; then cp vcpkg.json "$rec/vcpkg.json"; fi
mkdir -p "$PWD/vcpkg_installed/x64-linux/include" "$PWD/vcpkg_installed/x64-linux/lib/pkgconfig"
mkdir -p "$PWD/vcpkg_installed/vcpkg"
printf 'Package: fakelib\nVersion: 1.2.3\nArchitecture: x64-linux\nStatus: install ok installed\n\n' > "$PWD/vcpkg_installed/vcpkg/status"
exit 0
)SHIM";

static std::string make_shim(const std::string& dir) {
    write_file(dir + "/vcpkg", k_shim_script);
    std::error_code ec;
    fs::permissions(dir + "/vcpkg",
                    fs::perms::owner_read | fs::perms::owner_exec |
                        fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    ec);
    CHECK_MSG(!ec, "shim must be made executable: " + ec.message());
    return dir;
}

static std::string shim_env(const std::string& shim_dir,
                            const std::string& record) {
    return "SHIM_RECORD=" + record + " PATH=" + shim_dir + ":$PATH ";
}

// ---------------------------------------------------------------------------
// 7. vcpm-git registries: the composed-url law
// ---------------------------------------------------------------------------

static void test_vcpm_git_registry_forwarding() {
    const std::string tmp = make_tmpdir();
    if (tmp.empty()) return;
    // The registry base: a directory of package sub-repos. A vcpm-git
    // registry IS a directory tree; the wire url composes base + "/" +
    // package name — trailing slashes stripped, exactly one separator.
    const std::string base = tmp + "/reg";
    const std::string pkg = base + "/mathlib";
    write_file(pkg + "/vcpm.json", R"JSON({
  "name": "mathlib-pkg",
  "std": "c++20",
  "targets": {
    "regmath": {"type": "lib", "src": ["src/*.cpp"], "publicIncludeDirs": ["include"]}
  }
})JSON");
    write_file(pkg + "/src/math.cpp",
               "extern \"C\" int regmath_add(int a, int b) { return a + b + 7; }\n");
    write_file(pkg + "/include/regmath/math.hpp",
               "#pragma once\nextern \"C\" int regmath_add(int a, int b);\n");
    gitx(pkg, "init -q");
    gitx(pkg, "add -A");
    gitx(pkg, "commit -q -m s1");
    const std::string sha = git_sha(pkg);

    // The consumer root factory: an app that consumes the forwarded lib.
    // @URL@ -> the registry url spelling under test; @PIN@ -> the pin key.
    auto make_root = [&](const std::string& name, const std::string& url,
                          const std::string& pin) {
        const std::string root = tmp + "/" + name;
        std::string manifest = R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "registries": {"corp-git": {"kind": "vcpm-git", "url": "@URL@"}},
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"ml": {"registry": "corp-git", "package": "mathlib"@PIN@}}
})JSON";
        // Token substitution, the git-deps suite idiom: replace by TOKEN
        // LENGTH (a fixed 6 would eat the closing quote — @URL@ is 5).
        const auto put = [&](const std::string& token,
                             const std::string& value) {
            for (size_t p = 0;
                 (p = manifest.find(token)) != std::string::npos;) {
                manifest.replace(p, token.size(), value);
                p += value.size();
            }
        };
        put("@URL@", url);
        put("@PIN@", pin);
        write_file(root + "/vcpm.json", manifest);
        write_file(root + "/src/main.cpp",
                   "#include <regmath/math.hpp>\n#include <cstdio>\n"
                   "int main() { std::printf(\"%d\\n\", regmath_add(2, 3)); return 0; }\n");
        return root;
    };

    // Case 1: the rev pin. Install exits 0; the lock's git-channel evidence
    // carries the COMPOSED url and the full sha — parsed back through the
    // product's own total parser. The lock key is the MANIFEST key ("ml").
    const std::string root = make_root("root", "file://" + base,
                                       ", \"rev\": \"" + sha + "\"");
    auto i = run("cd " + root + " && VCPKG_ROOT= " + g_vcpm + " install");
    CHECK_MSG(i.code == 0, "vcpm-git registry install exits 0: " + i.out);
    const auto e = lock_git_entry(root, "ml");
    CHECK_MSG(!e.first.empty(), "the lock must carry the git evidence");
    CHECK_EQ(e.first, "file://" + base + "/mathlib");
    CHECK_EQ(e.second, sha);

    // The build lowers it like any git dep: lib rides, app links, runs.
    auto b = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_MSG(b.code == 0, "vcpm-git registry build exits 0: " + b.out);
    auto r = run(root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "the forwarded app must run: " + r.out);
    CHECK_EQ(trim(r.out), std::string("12")); // 2+3+7 — the lib lowered.

    // Case 2: the trailing-slash law. The same registry declared WITH a
    // trailing slash composes the IDENTICAL url — the lock proves it.
    const std::string root2 = make_root("root-slash", "file://" + base + "/",
                                        ", \"rev\": \"" + sha + "\"");
    auto i2 = run("cd " + root2 + " && VCPKG_ROOT= " + g_vcpm + " install");
    CHECK_MSG(i2.code == 0,
              "trailing-slash registry install exits 0: " + i2.out);
    const auto e2 = lock_git_entry(root2, "ml");
    CHECK(!e2.first.empty());
    CHECK_EQ(e2.first, "file://" + base + "/mathlib");
    CHECK_EQ(e2.second, sha);

    // Case 3: no pin — HEAD tracking. First resolution locks it (the R2
    // law, inherited by the in-place rewrite).
    const std::string root3 = make_root("root-nopin", "file://" + base, "");
    auto i3 = run("cd " + root3 + " && VCPKG_ROOT= " + g_vcpm + " install");
    CHECK_MSG(i3.code == 0, "unpinned registry dep install exits 0: " + i3.out);
    const auto e3 = lock_git_entry(root3, "ml");
    CHECK(!e3.first.empty());
    CHECK_EQ(e3.second, sha);
}

// ---------------------------------------------------------------------------
// 8. vcpkg registries: the rename law
// ---------------------------------------------------------------------------

static void test_vcpkg_kind_registry_renames_to_package() {
    const std::string tmp = make_tmpdir();
    if (tmp.empty()) return;
    const std::string shim = make_shim(tmp + "/shim");
    const std::string root = tmp + "/root";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "registries": {
    "corp-vcpkg": {"kind": "vcpkg", "repository": "https://git.corp.invalid/reg.git", "baseline": "9f8e7d6", "packages": ["fake-*"]}
  },
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"mydep": {"registry": "corp-vcpkg", "package": "fakelib"}}
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");
    auto i = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, tmp + "/rec") + " " +
                 g_vcpm + " install");
    CHECK_MSG(i.code == 0, "vcpkg-kind registry install exits 0: " + i.out);
    // THE RENAMING LAW: the wire carries the PACKAGE name, not the manifest
    // key. "mydep" never touches the generated manifest.
    const std::string gen_text = read_bytes(fs::path(tmp) / "rec" / "vcpkg.json");
    const auto gen = nlohmann::json::parse(gen_text, nullptr, false);
    CHECK(!gen.is_discarded());
    bool saw_fakelib = false;
    if (!gen.is_discarded() && gen.contains("dependencies") &&
        gen["dependencies"].is_array()) {
        CHECK_EQ(gen["dependencies"].size(), 1u);
        for (const auto& d : gen["dependencies"])
            if (d.is_string() && d.get<std::string>() == "fakelib")
                saw_fakelib = true;
    }
    CHECK_MSG(saw_fakelib, "the wire must carry the package name: " + gen_text);
    CHECK(gen_text.find("mydep") == std::string::npos);
    // The lock records the package name — the shim's status file's word,
    // verbatim (fakelib 1.2.3).
    CHECK_EQ(lock_dep_version(root, "fakelib"), std::string("1.2.3"));
}

static void test_two_registry_deps_same_package_dies() {
    // Two manifest keys forwarding to ONE package: the lock has one key per
    // name — the collision dies honestly, naming the package. Silent
    // last-wins would be the silent-failure class.
    const std::string tmp = make_tmpdir();
    if (tmp.empty()) return;
    const std::string shim = make_shim(tmp + "/shim");
    const std::string root = tmp + "/root";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "registries": {"corp-vcpkg": {"kind": "vcpkg", "repository": "https://git.corp.invalid/reg.git"}},
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {
    "alpha": {"registry": "corp-vcpkg", "package": "fakelib"},
    "beta": {"registry": "corp-vcpkg", "package": "fakelib"}
  }
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");
    auto i = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, tmp + "/rec") + " " +
                 g_vcpm + " install");
    CHECK_MSG(i.code != 0, "two deps forwarding to one package must die");
    CHECK(i.out.find("fakelib") != std::string::npos);
}

static void test_nested_registry_refusal_stays() {
    // V21 supersedes V13's scope law: a registry-kind dep nested in a path
    // dep's own manifest now RESOLVES through the ROOT's registry table
    // (pinned in test_v21_transitive_graph). What STAYS: registries are a
    // ROOT-LEVEL jurisdiction — this fixture's dep declares its own
    // registries block, which dies at PARSE time, naming the law (the
    // silent-ignore class: a nested table the resolver would never read).
    const std::string tmp = make_tmpdir();
    if (tmp.empty()) return;
    const std::string root = tmp + "/root";
    const std::string dep = tmp + "/dep";
    write_file(dep + "/vcpm.json", R"JSON({
  "name": "dep-math",
  "std": "c++20",
  "registries": {"corp-git": {"kind": "vcpm-git", "url": "https://git.corp.invalid/cpp/"}},
  "targets": {"dep_math": {"type": "lib", "src": ["src/*.cpp"], "publicIncludeDirs": ["include"]}},
  "deps": {"ml": {"registry": "corp-git", "package": "mathlib"}}
})JSON");
    write_file(dep + "/src/math.cpp",
               "extern \"C\" int dep_math_add(int a) { return a + 1; }\n");
    write_file(root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"dep-math": {"path": "../dep"}}
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");
    auto i = run(g_vcpm + " install " + root + "/vcpm.json");
    CHECK_MSG(i.code != 0, "a nested registries declaration must die");
    CHECK(i.out.find("root-level declaration only") != std::string::npos);
    CHECK(i.out.find(dep + "/vcpm.json") != std::string::npos);
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // The CLI path must be ABSOLUTE: fixtures cd into /tmp roots, where a
        // relative "build/vcpm" would vanish (house idiom, every suite).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_dep_string_channel_unchanged();
    test_path_dep_accepted();
    test_git_dep_accepted();
    test_registry_dep_accepted();
    test_dep_rejections();
    test_registry_block();
    test_registry_dep_requires_package();
    test_tag_rev_on_vcpkg_kind_dies();
    test_unknown_top_level_lists_registries();
    test_vcpm_git_registry_forwarding();
    test_vcpkg_kind_registry_renames_to_package();
    test_two_registry_deps_same_package_dies();
    test_nested_registry_refusal_stays();
    return harness::summary("test_v13_registries");
}
