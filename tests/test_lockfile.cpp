// tests/test_lockfile.cpp — the contract: the lockfile ("lockfile
// history").
//
// npm's package-lock lineage, C++ edition: a GENERATED artifact at the project
// root recording what the dependency graph actually resolved to, so installs are
// reproducible across machines and time. The laws pinned here:
//
//   1. A LOCKFILE IS BORN — a successful `vcpm install` writes vcpm.lock next
//      to vcpm.json: {"lockfileVersion": 1, "dependencies": {name: version}}.
//      Versions come VERBATIM from vcpkg's own status file (the ground truth
//      of what resolved — dpkg-control stanzas).
//      CAMELCASE LAW: multi-word keys are camelCase (lockfileVersion).
//   2. TOP-LEVEL ONLY — the lock records the project's declared deps, not
//      vcpkg's tooling (vcpkg-cmake rides the status file but NOT the lock).
//      Transitive history is vcpkg's domain (its baselines); schema sprawl is
//      the product killer.
//   3. DETERMINISM — the same resolution produces byte-identical lockfiles
//      (sorted keys, stable format, no paths, no timestamps).
//   4. PINNING — with a lockfile present, PERMISSIVE manifest specs (`*`,
//      empty) become EXACT pins in the generated .dependencies/vcpkg.json via
//      vcpkg's own overrides mechanism: an `overrides` entry
//      {name, version} plus the `builtin-baseline` the registry demands
//      (vcpkg 2026-11-30 REJECTS `name@=version` string syntax outright, and
//      every version constraint — overrides included — requires a
//      builtin-baseline). The baseline is a runtime probe of the
//      registry's HEAD (VCPKG_ROOT), never hardcoded. Unprobeable registry ->
//      honest degradation: bare names + a note.
//   4c. SPEC RESOLUTION ("vcpm resolves ranges itself") — npm-style ranges
//      have NO wire equivalent in vcpkg 2026-11-30 (`overrides` accepts only
//      exact version-DB entries; the object-form constraint field accepts
//      ONLY `version>=`). So vcpm reads the registry's OWN version database
//      ($VCPKG_ROOT/versions/<first-char>-/<name>.json — the layout real
//      vcpkg ships) and resolves EVERY spec form
//      (`^`, `~`, `>=`, `>`, `<`, `<=`, `=`, bare, space-separated
//      conjunctions; npm semantics) to the best exact pin, which rides via
//      overrides + builtin-baseline — the only probed-working wire. The
//      `name@spec` string form is DEAD: every generated dependency is a bare
//      name. An unresolvable spec dies honestly at install; an unprobeable
//      registry (no VCPKG_ROOT / no versions/ layout) degrades to bare names
//      + a note — the law, extended.
//   4b. RENDERED VERSIONS — vcpkg's status file splits Version from
//      Port-Version; the resolved version renders as `version#port-version`
//      (port-version when nonzero — `vcpkg help versioning`). The lock and
//      the overrides record the RENDERED form: an exact pin must match a
//      version that exists (probed: an unrendered `3.2.2` override dies in
//      the shallow clone's history fetch; `3.2.2#1` resolves).
//   5. TOTALITY — a corrupt or wrong-shape vcpm.lock dies at parse time with
//      file:line:col: error: diagnostics, exit nonzero, and vcpkg NEVER runs
//      (fail fast; the sacred total-parser law extends to the lock).
//   6. FAILURE HONESTY — a failed install (vcpkg exit != 0) never touches the
//      lock. No phantom history.
//   7. EVOLUTION — the lock tracks the manifest: deps added between installs
//      appear on the next successful install; the lock is rewritten from
//      evidence every time, never merged by hope.
//   8. NO DEPS, NO LOCK — a manifest with zero deps produces no artifact.
//      Evidence before existence.
//
// Magic numbers are evidence: every literal below is a claim the implementation
// must honor.

#include "vcpm/lockfile.hpp"

#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/wait.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (same house style as the other suites)
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                  // per-run fixture dir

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

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

static bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v10lock-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// ---------------------------------------------------------------------------
// the fake-vcpkg shim (slim sibling of the one): records the invocation,
// fabricates ONE triplet dir (install's structural minimum), and writes a
// REALISTIC status file — dpkg-control stanzas, the same lie reality tells
// (vcpkg 2026-11-30 writes vcpkg_installed/vcpkg/{status,...}).
//
// Knobs:
//   SHIM_RECORD            record dir (argv/cwd/env/vcpkg.json spy contract)
//   SHIM_EXIT              vcpkg's exit code (default 0)
//   SHIM_FAKELIB_VERSION   the version fakelib resolves to (default 1.2.3)
//   SHIM_FAKELIB_PORTVERSION  the Port-Version field (default: ABSENT — the
//                          status file splits Version from Port-Version, and
//                          the resolved version renders as version#portversion)
//   SHIM_EXTRA_STATUS      file whose contents APPEND extra stanzas (the
//                          manifest-evolution fixture)
// ---------------------------------------------------------------------------

static const char* k_shim_script = R"SHIM(#!/bin/bash
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
mkdir -p "$rec"
printf '%s\n' "$@" > "$rec/argv"
pwd > "$rec/cwd"
env | sort > "$rec/env"
if [ -n "${VCPKG_DEFAULT_BINARY_CACHE:-}" ] && [ ! -d "$VCPKG_DEFAULT_BINARY_CACHE" ]; then
  echo "error: Environment variable VCPKG_DEFAULT_BINARY_CACHE must be a directory (was: $VCPKG_DEFAULT_BINARY_CACHE)" >&2
  exit 1
fi
if [ -f vcpkg.json ]; then cp vcpkg.json "$rec/vcpkg.json"; fi
for t in ${SHIM_TRIPLETS:-x64-linux}; do
  mkdir -p "$PWD/vcpkg_installed/$t/include" "$PWD/vcpkg_installed/$t/lib/pkgconfig"
done
mkdir -p "$PWD/vcpkg_installed/vcpkg"
{
  printf 'Package: fakelib\nVersion: %s\n' "${SHIM_FAKELIB_VERSION:-1.2.3}"
  if [ -n "${SHIM_FAKELIB_PORTVERSION:-}" ]; then
    printf 'Port-Version: %s\n' "$SHIM_FAKELIB_PORTVERSION"
  fi
  printf 'Architecture: x64-linux\nStatus: install ok installed\n\n'
  printf 'Package: vcpkg-cmake\nVersion: 2026-11-09\nArchitecture: x64-linux\nStatus: install ok installed\n\n'
  if [ -n "${SHIM_EXTRA_STATUS:-}" ] && [ -f "$SHIM_EXTRA_STATUS" ]; then cat "$SHIM_EXTRA_STATUS"; fi
} > "$PWD/vcpkg_installed/vcpkg/status"
exit "${SHIM_EXIT:-0}"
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

// The generated .dependencies/vcpkg.json the shim copied out: the dependencies
// array as written strings ("fakelib", ... — bare names only, the
// `name@spec` form is dead; resolved pins ride "overrides").
static std::vector<std::string> recorded_deps(const std::string& rec) {
    std::vector<std::string> out;
    std::string text = read_file(rec + "/vcpkg.json");
    try {
        auto j = nlohmann::json::parse(text);
        if (j.contains("dependencies") && j["dependencies"].is_array()) {
            for (const auto& d : j["dependencies"])
                if (d.is_string()) out.push_back(d.get<std::string>());
        }
    } catch (...) {
    }
    return out;
}

static bool has_dep(const std::vector<std::string>& deps,
                    const std::string& want) {
    for (const auto& d : deps)
        if (d == want) return true;
    return false;
}

// The vcpm.lock at a fixture root, parsed. ALWAYS returns an object: a
// missing/corrupt lock becomes the empty object, so the CHECK lines below
// report a clean failure (missing key -> default), never an abort. A RED test
// must fail clean, not core-dump.
static nlohmann::json read_lock(const std::string& root) {
    try {
        auto j = nlohmann::json::parse(read_file(root + "/vcpm.lock"));
        if (j.is_object()) return j;
    } catch (...) {
    }
    return nlohmann::json::object();
}

// The FULL generated manifest the shim copied out — the structural oracle for
// overrides/builtin-baseline (recorded_deps only sees string-form deps).
static nlohmann::json recorded_gen(const std::string& rec) {
    try {
        auto j = nlohmann::json::parse(read_file(rec + "/vcpkg.json"));
        if (j.is_object()) return j;
    } catch (...) {
    }
    return nlohmann::json::object();
}

static std::string trim_copy(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    size_t e = s.find_last_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    return s.substr(b, e - b + 1);
}

// A probeable "registry": a real git repo with a HEAD commit. The baseline is
// a runtime probe of the registry's HEAD — the fixture provides the repo, the
// implementation must provide the probe. Never a hardcoded sha.
static std::string make_git_repo(const std::string& dir) {
    write_file(dir + "/keep.txt", "registry fixture\n");
    run("git init -q '" + dir + "'");
    run("git -C '" + dir + "' add -A");
    run("git -C '" + dir + "' -c user.email=vcpm@fixture -c user.name=fixture "
        "commit -q -m fixture");
    return dir;
}

static std::string git_head_sha(const std::string& dir) {
    auto r = run("git -C '" + dir + "' rev-parse HEAD");
    return trim_copy(r.out);
}

// A probeable VERSION DATABASE — a git repo carrying the vcpkg
// version-DB layout ($VCPKG_ROOT/versions/<first-char>-/<name>.json, the
// shape real vcpkg 2026-11-30 ships). Every version
// below is EVIDENCE: the set is chosen so each comparator law has a boundary
// to prove (0.0.3/0.0.4 pin ^0.0.x, 0.2.5/0.3.0 pin the major-0 rule,
// 1.2.3#2/1.3.0 pin ~ and ^, 2.5.0#1/3.0.0 pin the strict bounds). The
// resolver matches on `version` ONLY; port-version rides the rendered pin
// (law 4b: `version#port-version` when nonzero). git-tree values are fake
// hex — the resolver never looks at them; their SHAPE is the claim.
static std::string make_version_db_registry(const std::string& dir) {
    write_file(dir + "/versions/f-/fakelib.json", R"JSON({
  "versions": [
    {"git-tree": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "version": "3.0.0", "port-version": 0},
    {"git-tree": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "version": "2.5.0", "port-version": 1},
    {"git-tree": "cccccccccccccccccccccccccccccccccccccccc", "version": "2.0.0", "port-version": 0},
    {"git-tree": "dddddddddddddddddddddddddddddddddddddddd", "version": "1.3.0", "port-version": 0},
    {"git-tree": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee", "version": "1.2.3", "port-version": 2},
    {"git-tree": "ffffffffffffffffffffffffffffffffffffffff", "version": "0.3.0", "port-version": 0},
    {"git-tree": "0123456789abcdef0123456789abcdef012345", "version": "0.2.5", "port-version": 0},
    {"git-tree": "fedcba9876543210fedcba9876543210fedcba", "version": "0.0.4", "port-version": 0},
    {"git-tree": "00112233445566778899aabbccddeeff001122", "version": "0.0.3", "port-version": 0}
  ]
})JSON");
    return make_git_repo(dir);
}

// ---------------------------------------------------------------------------
// 1. a lockfile is born
// ---------------------------------------------------------------------------

static void test_install_writes_lockfile() {
    std::string root = g_tmp + "/lock-born";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim1");
    auto r = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec1") +
                 " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    CHECK_MSG(file_exists(root + "/vcpm.lock"),
              "a successful install must write vcpm.lock at the project root");
    auto lock = read_lock(root);
    CHECK(lock.is_object());
    CHECK_EQ(lock.value("lockfileVersion", -1), 1);
    CHECK(lock.contains("dependencies"));
    CHECK(lock["dependencies"].is_object());
    // The resolved version, VERBATIM from vcpkg's status file (evidence, not
    // folklore): the shim says fakelib resolved to 1.2.3.
    std::string ver;
    if (lock["dependencies"].is_object() &&
        lock["dependencies"].contains("fakelib")) {
        const auto& v = lock["dependencies"]["fakelib"];
        if (v.is_string()) ver = v.get<std::string>();
    }
    CHECK_EQ(ver, std::string("1.2.3"));
    // TOP-LEVEL ONLY: vcpkg's own tooling (vcpkg-cmake in the status file) is
    // vcpkg's history, not the project's. The lock records declared deps.
    CHECK(!lock["dependencies"].contains("vcpkg-cmake"));
    // Closed shape: no unknown top-level fields beyond the two laws.
    int extra = 0;
    if (lock.is_object())
        for (auto it = lock.begin(); it != lock.end(); ++it) {
            const std::string k = it.key();
            if (k != "lockfileVersion" && k != "dependencies") ++extra;
        }
    CHECK_EQ(extra, 0);
}

// ---------------------------------------------------------------------------
// 2. determinism: byte-identical lockfiles, no paths inside
// ---------------------------------------------------------------------------

static void test_lockfile_is_deterministic() {
    const char* manifest =
        R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON";
    std::string shim = make_shim(g_tmp + "/shim2");
    std::string a = g_tmp + "/det-a";
    std::string b = g_tmp + "/det-b";
    write_file(a + "/vcpm.json", manifest);
    write_file(b + "/vcpm.json", manifest);
    auto r1 = run("cd " + a + " && " + shim_env(shim, g_tmp + "/rec2a") +
                  " " + g_vcpm + " install");
    auto r2 = run("cd " + b + " && " + shim_env(shim, g_tmp + "/rec2b") +
                  " " + g_vcpm + " install");
    CHECK_MSG(r1.code == 0 && r2.code == 0,
              "both installs must succeed: " + r1.out + r2.out);
    std::string la = read_file(a + "/vcpm.lock");
    std::string lb = read_file(b + "/vcpm.lock");
    CHECK_MSG(!la.empty(), "lockfile a must exist");
    // Same resolution -> same bytes. Different roots, different absolute
    // paths: if a path or timestamp leaked into the lock, these differ.
    CHECK_MSG(la == lb, "lockfiles must be byte-identical for identical "
                        "resolutions");
    // Reinstall in-place: the lock is rewritten from evidence, byte-stable.
    auto r3 = run("cd " + a + " && " + shim_env(shim, g_tmp + "/rec2a2") +
                  " " + g_vcpm + " install");
    CHECK_MSG(r3.code == 0, "reinstall must succeed: " + r3.out);
    CHECK_MSG(read_file(a + "/vcpm.lock") == la,
              "reinstall must not drift the lockfile");
}

// ---------------------------------------------------------------------------
// 3. pinning: permissive specs become exact constraints; explicit ride through
// ---------------------------------------------------------------------------

static void test_lockfile_pins_permissive_specs() {
    std::string root = g_tmp + "/pin";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim3");
    std::string registry = make_git_repo(g_tmp + "/pin-registry");
    // Install #1: no lockfile yet -> the bare name (the normalization law),
    // no overrides, no baseline: nothing to pin, nothing to demand.
    auto r1 = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec3a") +
                  " " + g_vcpm + " install");
    CHECK_MSG(r1.code == 0, "first install must succeed: " + r1.out);
    CHECK_MSG(file_exists(root + "/vcpm.lock"),
              "first install must write the lock");
    CHECK(has_dep(recorded_deps(g_tmp + "/rec3a"), "fakelib"));
    auto gen1 = recorded_gen(g_tmp + "/rec3a");
    CHECK(!gen1.contains("overrides"));
    CHECK(!gen1.contains("builtin-baseline"));
    // Install #2: the lock exists AND the registry is probeable -> the
    // permissive spec is pinned EXACTLY, via vcpkg's own overrides mechanism
    // (`name@=version` string syntax is rejected outright; overrides +
    // builtin-baseline is the channel that resolves). This is the
    // reproducibility payoff: the same manifest now demands exactly fakelib
    // 1.2.3, today and on any machine, forever.
    auto r2 = run("cd " + root + " && VCPKG_ROOT='" + registry + "' " +
                  shim_env(shim, g_tmp + "/rec3b") + " " + g_vcpm + " install");
    CHECK_MSG(r2.code == 0, "second install must succeed: " + r2.out);
    auto deps = recorded_deps(g_tmp + "/rec3b");
    CHECK_MSG(has_dep(deps, "fakelib"),
              "a pinned dep stays a bare name in dependencies; got:");
    for (const auto& d : deps)
        std::printf("    dep: %s\n", d.c_str());
    auto gen2 = recorded_gen(g_tmp + "/rec3b");
    // The baseline: the registry's own HEAD — a runtime probe, verbatim.
    std::string baseline;
    if (gen2.contains("builtin-baseline") &&
        gen2["builtin-baseline"].is_string())
        baseline = gen2["builtin-baseline"].get<std::string>();
    CHECK_MSG(!baseline.empty(),
              "pinning demands a builtin-baseline (vcpkg rejects overrides "
              "without one); got: " + gen2.dump());
    CHECK_EQ(baseline, git_head_sha(registry));
    // The override: exactly one entry, {name: fakelib, version: 1.2.3}.
    bool ov_ok = false;
    if (gen2.contains("overrides") && gen2["overrides"].is_array() &&
        gen2["overrides"].size() == 1) {
        const auto& ov = gen2["overrides"][0];
        ov_ok = ov.is_object() && ov.contains("name") &&
                ov["name"].is_string() && ov["name"] == "fakelib" &&
                ov.contains("version") && ov["version"].is_string() &&
                ov["version"] == "1.2.3";
    }
    CHECK_MSG(ov_ok, "overrides must carry the exact resolved version; got: " +
                         (gen2.contains("overrides")
                              ? gen2["overrides"].dump()
                              : std::string("<no overrides>")));
    // Install #3: the lock is byte-stable under pinning (determinism holds).
    auto lock2 = read_file(root + "/vcpm.lock");
    auto r3 = run("cd " + root + " && VCPKG_ROOT='" + registry + "' " +
                  shim_env(shim, g_tmp + "/rec3c") + " " + g_vcpm + " install");
    CHECK_MSG(r3.code == 0, "third install must succeed: " + r3.out);
    CHECK_MSG(read_file(root + "/vcpm.lock") == lock2,
              "pinning must not drift the lockfile");
}

static void test_lockfile_renders_port_version() {
    // vcpkg's status file splits Version from Port-Version; the resolved
    // version renders as version#port-version (`vcpkg help versioning`). The
    // lock and the override carry the RENDERED form: an exact pin must match
    // a version that exists (probed: an unrendered override dies in the
    // shallow clone's history fetch; the rendered one resolves).
    std::string root = g_tmp + "/portver";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim-pv");
    std::string registry = make_git_repo(g_tmp + "/pv-registry");
    auto r = run("cd " + root + " && SHIM_FAKELIB_PORTVERSION=2 " +
                 shim_env(shim, g_tmp + "/rec-pv1") + " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    auto lock = read_lock(root);
    std::string ver;
    if (lock["dependencies"].is_object() &&
        lock["dependencies"].contains("fakelib"))
        ver = lock["dependencies"]["fakelib"].get<std::string>();
    CHECK_EQ(ver, std::string("1.2.3#2"));
    // The second install pins with the rendered form in the override.
    auto r2 = run("cd " + root + " && SHIM_FAKELIB_PORTVERSION=2 " +
                  "VCPKG_ROOT='" + registry + "' " +
                  shim_env(shim, g_tmp + "/rec-pv2") + " " + g_vcpm + " install");
    CHECK_MSG(r2.code == 0, "second install must succeed: " + r2.out);
    auto gen = recorded_gen(g_tmp + "/rec-pv2");
    bool ov_ok = false;
    if (gen.contains("overrides") && gen["overrides"].is_array() &&
        gen["overrides"].size() == 1) {
        const auto& ov = gen["overrides"][0];
        ov_ok = ov.is_object() && ov.contains("version") &&
                ov["version"].is_string() && ov["version"] == "1.2.3#2";
    }
    CHECK_MSG(ov_ok, "the override must carry the rendered version; got: " +
                         (gen.contains("overrides") ? gen["overrides"].dump()
                                                    : std::string("<none>")));
}

static void test_pinning_degrades_without_registry() {
    // No VCPKG_ROOT -> no probeable registry -> no baseline -> no overrides.
    // Honest degradation: bare names (the permissive behavior), install still
    // succeeds, the lock still records the evidence. Pinning is a payoff, not
    // a footgun.
    std::string root = g_tmp + "/degrade";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim-dg");
    auto r1 = run("cd " + root + " && VCPKG_ROOT= " +
                  shim_env(shim, g_tmp + "/rec-dg1") + " " + g_vcpm +
                  " install");
    CHECK_MSG(r1.code == 0, "first install must succeed: " + r1.out);
    auto r2 = run("cd " + root + " && VCPKG_ROOT= " +
                  shim_env(shim, g_tmp + "/rec-dg2") + " " + g_vcpm +
                  " install");
    CHECK_MSG(r2.code == 0,
              "an unprobeable registry must degrade, not fail: " + r2.out);
    auto deps = recorded_deps(g_tmp + "/rec-dg2");
    CHECK_MSG(has_dep(deps, "fakelib"),
              "degraded pinning keeps the bare name; got:");
    for (const auto& d : deps)
        std::printf("    dep: %s\n", d.c_str());
    auto gen = recorded_gen(g_tmp + "/rec-dg2");
    CHECK(!gen.contains("overrides"));
    CHECK(!gen.contains("builtin-baseline"));
    // The lock still records the evidence (history is history, pinning or not).
    auto lock = read_lock(root);
    std::string ver;
    if (lock["dependencies"].is_object() &&
        lock["dependencies"].contains("fakelib"))
        ver = lock["dependencies"]["fakelib"].get<std::string>();
    CHECK_EQ(ver, std::string("1.2.3"));
}

// ---------------------------------------------------------------------------
// 10. spec resolution — vcpm resolves ranges itself. npm-style ranges have
//     NO wire equivalent in vcpkg 2026-11-30, so the resolver reads the
//     registry's version database and pins the best exact match via
//     overrides + builtin-baseline. The
//     `name@spec` string form is DEAD: every generated dependency is a bare
//     name, every pin rides the overrides.
// ---------------------------------------------------------------------------

// The resolution oracle: one `vcpm install` against a VCPKG_ROOT registry,
// the spec the only dep. Returns the exit code, the override pin the generated
// manifest carries ("" when none), and the wire law's shape (every string
// dep rode BARE; a builtin-baseline accompanied the overrides).
struct resolution {
    int code;
    std::string out;
    std::string pin;     // the rendered override version ("" = no override)
    bool bare_deps;       // no '@' anywhere in the string dep list
    bool has_baseline;    // builtin-baseline present
};

static resolution resolve_once(const std::string& registry,
                              const std::string& tag,
                              const std::string& spec) {
    const std::string root = g_tmp + "/resolve-" + tag;
    nlohmann::json m;
    m["name"] = "f";
    m["deps"]["fakelib"] = spec;
    write_file(root + "/vcpm.json", m.dump(2) + "\n");
    const std::string shim = make_shim(g_tmp + "/shim-res-" + tag);
    const std::string rec = g_tmp + "/rec-res-" + tag;
    auto r = run("cd " + root + " && VCPKG_ROOT='" + registry + "' " +
                 shim_env(shim, rec) + " " + g_vcpm + " install");
    resolution res{r.code, r.out, "", true, false};
    auto gen = recorded_gen(rec);
    if (gen.contains("overrides") && gen["overrides"].is_array() &&
        gen["overrides"].size() == 1) {
        const auto& ov = gen["overrides"][0];
        if (ov.is_object() && ov.contains("version") &&
            ov["version"].is_string())
            res.pin = ov["version"].get<std::string>();
    }
    for (const auto& d : recorded_deps(rec))
        if (d.find('@') != std::string::npos) res.bare_deps = false;
    res.has_baseline = gen.contains("builtin-baseline");
    return res;
}

static void test_explicit_specs_resolve_against_version_db() {
    const std::string registry = make_version_db_registry(g_tmp + "/vdb");
    // Every line is npm-semver evidence (the comparator law):
    struct case_t {
        const char* tag;
        const char* spec;
        const char* pin; // "" = the spec must DIE (unresolvable)
    } cases[] = {
        {"caret-2", "^2.0.0", "2.5.0#1"},             // >=2.0.0 <3.0.0
        {"caret-1", "^1.2.3", "1.3.0"},               // >=1.2.3 <2.0.0
        {"tilde-patch", "~1.2.3", "1.2.3#2"},         // >=1.2.3 <1.3.0
        {"tilde-minor", "~1.2", "1.2.3#2"},           // ~1.2 → >=1.2.0 <1.3.0
        {"tilde-major", "~1", "1.3.0"},               // ~1 → >=1.0.0 <2.0.0
        {"ge-padded", ">=2", "3.0.0"},                // missing parts pad 0
        {"gt-strict", ">3.0.0", ""},                  // strict > — nothing above
        {"lt-strict", "<3.0.0", "2.5.0#1"},           // strict < — 3.0.0 out
        {"le-inclusive", "<=3.0.0", "3.0.0"},         // <= is inclusive
        {"exact", "=1.2.3", "1.2.3#2"},               // =version
        {"bare-version", "1.2.3", "1.2.3#2"},         // bare version → exact
        {"caret-major0", "^0.2.5", "0.2.5"},          // ^0.2.x → <0.3.0
        {"caret-zero0", "^0.0.3", "0.0.3"},           // ^0.0.x → <0.0.4
        {"conjunction", ">=1.0.0 <3.0.0", "2.5.0#1"}, // space-joined AND
        {"caret-unresolvable", "^9.0.0", ""},         // no match → dies
        {"range-empty", ">=0.0.1 <0.0.2", ""},        // empty range → dies
    };
    for (const auto& c : cases) {
        const auto res = resolve_once(registry, c.tag, c.spec);
        if (c.pin[0] == '\0') {
            CHECK_MSG(res.code != 0,
                      std::string("spec \"") + c.spec +
                          "\" must die unresolvable; exit " +
                          std::to_string(res.code));
            CHECK_MSG(res.out.find(c.spec) != std::string::npos,
                      std::string("the diagnostic must name the spec \"") +
                          c.spec + "\"; got: " + res.out);
            continue;
        }
        CHECK_MSG(res.code == 0, std::string("spec \"") + c.spec +
                                     "\" must resolve; got: " + res.out);
        CHECK_EQ(res.pin, std::string(c.pin));
        CHECK_MSG(res.bare_deps,
                  std::string("the wire law: deps ride BARE, never name@spec "
                             "(spec \"") + c.spec + "\")");
        CHECK_MSG(res.has_baseline,
                  std::string("the resolved pin rides a builtin-baseline "
                             "(spec \"") + c.spec + "\")");
    }
    // Determinism: the same DB answers the same pin, twice.
    const auto again = resolve_once(registry, "caret-2", "^2.0.0");
    CHECK_EQ(again.pin, std::string("2.5.0#1"));
    // The lock still records HISTORY — the status file's word, verbatim
    // (the shim's default: Version 1.2.3, no Port-Version).
    auto lock = read_lock(g_tmp + "/resolve-caret-2");
    std::string ver;
    if (lock["dependencies"].is_object() &&
        lock["dependencies"].contains("fakelib"))
        ver = lock["dependencies"]["fakelib"].get<std::string>();
    CHECK_EQ(ver, std::string("1.2.3"));
}

static void test_explicit_specs_degrade_without_registry() {
    // The law, extended to explicit specs: no probeable registry ->
    // nothing to resolve against -> honest degradation to bare names, exit
    // 0, a note. Pinning is a payoff, not a footgun.
    std::string root = g_tmp + "/explicit-degrade";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "^2.0.0" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim4");
    auto r = run("cd " + root + " && VCPKG_ROOT= " +
                 shim_env(shim, g_tmp + "/rec4a") + " " + g_vcpm +
                 " install");
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    CHECK_MSG(r.out.find("no probeable registry") != std::string::npos,
              "the degradation must be honest (a note): " + r.out);
    auto deps = recorded_deps(g_tmp + "/rec4a");
    CHECK_MSG(has_dep(deps, "fakelib"),
              "degraded explicit specs ride as bare names:");
    for (const auto& d : deps) {
        std::printf("    dep: %s\n", d.c_str());
        CHECK_MSG(d.find('@') == std::string::npos,
                  "the `name@spec` wire form is dead: " + d);
    }
    auto gen = recorded_gen(g_tmp + "/rec4a");
    CHECK(!gen.contains("overrides"));
    CHECK(!gen.contains("builtin-baseline"));
    // ...and the lock still records what resolved (history is history,
    // pinning or not).
    auto lock = read_lock(root);
    std::string ver;
    if (lock.is_object() && lock["dependencies"].is_object() &&
        lock["dependencies"].contains("fakelib"))
        ver = lock["dependencies"]["fakelib"].get<std::string>();
    CHECK_EQ(ver, std::string("1.2.3"));
    // A git repo WITHOUT the versions/ layout is equally unprobeable: it
    // must degrade, not fail.
    std::string bare = make_git_repo(g_tmp + "/vdb-bare");
    auto r2 = run("cd " + root + " && VCPKG_ROOT='" + bare + "' " +
                  shim_env(shim, g_tmp + "/rec4b") + " " + g_vcpm +
                  " install");
    CHECK_MSG(r2.code == 0,
              "a registry without a version DB must degrade, not fail: " +
                  r2.out);
    CHECK(has_dep(recorded_deps(g_tmp + "/rec4b"), "fakelib"));
}

// ---------------------------------------------------------------------------
// 4. totality: a corrupt lock dies at parse time, vcpkg never runs
// ---------------------------------------------------------------------------

static void test_corrupt_lockfile_fails_fast() {
    std::string root = g_tmp + "/corrupt";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    write_file(root + "/vcpm.lock", "this is not json at all {{{");
    std::string shim = make_shim(g_tmp + "/shim5");
    std::string rec = g_tmp + "/rec5";
    auto r = run("cd " + root + " && " + shim_env(shim, rec) + " " +
                 g_vcpm + " install");
    CHECK_MSG(r.code != 0, "a corrupt lockfile must fail install");
    CHECK_MSG(r.out.find("vcpm.lock") != std::string::npos,
              "the diagnostic must name the lockfile: " + r.out);
    CHECK_MSG(r.out.find("error:") != std::string::npos,
              "the diagnostic must be an error: " + r.out);
    // Fail fast: vcpkg must NOT have run (the spy record stays empty).
    CHECK(!file_exists(rec + "/argv"));
}

static void test_lockfile_shape_is_validated() {
    std::string shim = make_shim(g_tmp + "/shim6");
    struct case_t {
        const char* name;
        std::string lock;
    } cases[] = {
        {"deps-not-object",
         R"JSON({"lockfileVersion": 1, "dependencies": []})JSON"},
        {"version-not-int",
         R"JSON({"lockfileVersion": "1", "dependencies": {}})JSON"},
        {"unknown-field",
         R"JSON({"lockfileVersion": 1, "dependencies": {}, "extra": true})JSON"},
        {"future-version",
         // Version 2 is LEGAL now (the transitive deps edges ride
         // it) — the "future" death moves to version 3.
         R"JSON({"lockfileVersion": 3, "dependencies": {}})JSON"},
    };
    for (const auto& c : cases) {
        std::string root = g_tmp + "/shape-" + c.name;
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
        write_file(root + "/vcpm.lock", c.lock);
        std::string rec = g_tmp + "/rec-shape-" + c.name;
        auto r = run("cd " + root + " && " + shim_env(shim, rec) + " " +
                     g_vcpm + " install");
        CHECK_MSG(r.code != 0,
                  std::string("lock shape case '") + c.name +
                      "' must fail install");
        CHECK_MSG(r.out.find("error:") != std::string::npos,
                  std::string("lock shape case '") + c.name +
                      "' must diagnose: " + r.out);
        CHECK(!file_exists(rec + "/argv")); // vcpkg never runs
    }
    // A VALID lock passes the shape gate (install proceeds).
    std::string root = g_tmp + "/shape-ok";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    write_file(root + "/vcpm.lock",
               R"JSON({"lockfileVersion": 1, "dependencies": {"fakelib": "9.9.9"}})JSON");
    auto r = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec-shape-ok") +
                 " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "a valid lock must not block install: " + r.out);
}

// ---------------------------------------------------------------------------
// 5. failure honesty: a failed install never touches the lock
// ---------------------------------------------------------------------------

static void test_failed_install_keeps_the_lock() {
    std::string root = g_tmp + "/failed";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim7");
    auto r1 = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec7a") +
                  " " + g_vcpm + " install");
    CHECK_MSG(r1.code == 0, "first install must succeed: " + r1.out);
    std::string lock_before = read_file(root + "/vcpm.lock");
    CHECK_MSG(!lock_before.empty(), "the lock must exist after success");
    // Now vcpkg fails: install exits with vcpkg's code, and the lock is
    // untouched — byte for byte. No phantom history.
    auto r2 = run("cd " + root + " && SHIM_EXIT=3 " +
                  shim_env(shim, g_tmp + "/rec7b") + " " + g_vcpm + " install");
    CHECK_EQ(r2.code, 3);
    CHECK_MSG(file_exists(root + "/vcpm.lock"),
              "a failed install must not DELETE the lock");
    CHECK_MSG(read_file(root + "/vcpm.lock") == lock_before,
              "a failed install must not REWRITE the lock");
}

// ---------------------------------------------------------------------------
// 6. evolution: the lock tracks the manifest across installs
// ---------------------------------------------------------------------------

static void test_lockfile_tracks_manifest_evolution() {
    std::string root = g_tmp + "/evolve";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim8");
    // HERMETIC PROBE CONTROL (the V2.2 lock-hygiene law): the lock writer
    // mirrors the system-first filter — a dep the host's pkg-config
    // resolves rides the SYSTEM channel, never the lock. This test is about
    // LOCK EVOLUTION, not about this box's .pc files (zlib IS host-
    // resolvable on plenty of hosts): the probe must see a host that
    // resolves NOTHING, so every declared dep rides vcpkg and the
    // evolution story stays honest.
    write_file(g_tmp + "/no-pc", "#!/bin/bash\nexit 1\n");
    std::error_code pce;
    fs::permissions(g_tmp + "/no-pc",
                    fs::perms::owner_read | fs::perms::owner_exec |
                        fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    pce);
    CHECK_MSG(!pce, "the no-pc probe must be executable: " + pce.message());
    const std::string no_pc = "PKG_CONFIG=" + g_tmp + "/no-pc ";
    auto r1 = run("cd " + root + " && " + no_pc +
                 shim_env(shim, g_tmp + "/rec8a") + " " + g_vcpm + " install");
    CHECK_MSG(r1.code == 0, "first install must succeed: " + r1.out);
    auto lock1 = read_lock(root);
    CHECK(lock1["dependencies"].contains("fakelib"));
    CHECK(!lock1["dependencies"].contains("zlib"));
    // The project grows a dep: zlib joins the manifest, and the status file
    // (the extra stanza fixture) proves what it resolved to.
    write_file(g_tmp + "/extra-status",
               "Package: zlib\nVersion: 1.3.1\nArchitecture: x64-linux\n"
               "Status: install ok installed\n\n");
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*", "zlib": "*" }})JSON");
    std::string registry = make_git_repo(g_tmp + "/evolve-registry");
    auto r2 = run("cd " + root + " && " + no_pc +
                  "SHIM_EXTRA_STATUS=" + g_tmp +
                  "/extra-status VCPKG_ROOT='" + registry + "' " +
                  shim_env(shim, g_tmp + "/rec8b") + " " +
                  g_vcpm + " install");
    CHECK_MSG(r2.code == 0, "second install must succeed: " + r2.out);
    auto lock2 = read_lock(root);
    CHECK(lock2["dependencies"].contains("fakelib"));
    CHECK(lock2["dependencies"].contains("zlib"));
    std::string zver;
    if (lock2["dependencies"].contains("zlib"))
        zver = lock2["dependencies"]["zlib"].get<std::string>();
    CHECK_EQ(zver, std::string("1.3.1"));
    // The generated vcpkg.json now pins fakelib via overrides (lock history),
    // while zlib is still permissive-on-first-record... no: the lock written by
    // install #2 includes zlib, so install #3 pins BOTH. Evolution is
    // self-healing.
    auto deps2 = recorded_deps(g_tmp + "/rec8b");
    CHECK_MSG(has_dep(deps2, "fakelib"),
              "a pinned dep stays a bare name; got:");
    for (const auto& d : deps2)
        std::printf("    dep: %s\n", d.c_str());
    auto gen2 = recorded_gen(g_tmp + "/rec8b");
    bool ov_ok = false;
    if (gen2.contains("overrides") && gen2["overrides"].is_array() &&
        gen2["overrides"].size() == 1) {
        const auto& ov = gen2["overrides"][0];
        ov_ok = ov.is_object() && ov.contains("name") && ov["name"] == "fakelib" &&
                ov.contains("version") && ov["version"] == "1.2.3";
    }
    CHECK_MSG(ov_ok, "fakelib must be pinned via overrides; got: " +
                         (gen2.contains("overrides") ? gen2["overrides"].dump()
                                                      : std::string("<none>")));
    CHECK(!has_dep(deps2, "zlib@")); // zlib: permissive until its first record
}

// ---------------------------------------------------------------------------
// 7. no deps, no lock
// ---------------------------------------------------------------------------

static void test_no_deps_no_lockfile() {
    std::string root = g_tmp + "/nodeps";
    write_file(root + "/vcpm.json", R"JSON({"name": "f"})JSON");
    std::string shim = make_shim(g_tmp + "/shim9");
    auto r = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec9") +
                 " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "install with no deps must exit 0: " + r.out);
    CHECK_MSG(!file_exists(root + "/vcpm.lock"),
              "no deps -> no lockfile (no artifact without evidence)");
}

// ---------------------------------------------------------------------------
// 8. the pkg-config channel stays out of the lock
// ---------------------------------------------------------------------------

static void test_lockfile_records_vcpkg_channel_only() {
    std::string root = g_tmp + "/channel";
    // gtest_main can never be a vcpkg package name (underscore): it rides the
    // pkg-config channel only and must NOT appear in the lock — the lock
    // records the VCPKG resolution, verbatim.
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": { "fakelib": "*", "gtest_main": "*" }})JSON");
    std::string shim = make_shim(g_tmp + "/shim10");
    auto r = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec10") +
                 " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    auto lock = read_lock(root);
    CHECK(lock["dependencies"].contains("fakelib"));
    CHECK(!lock["dependencies"].contains("gtest_main"));
}

// ---------------------------------------------------------------------------
// 9. the git pin shape — closed, total, deterministic
// ---------------------------------------------------------------------------

static void test_git_pin_lock_shape() {
    // A git-channel entry is an OBJECT {url, rev}; the vcpkg channel stays
    // a string. Both ride the same dependencies map, sorted together.
    auto ok = vcpm::lockfile::parse(R"JSON({"lockfileVersion": 1, "dependencies": {"fakelib": "1.2.3", "gitdep": {"url": "file:///x/y.git", "rev": "abc123"}}})JSON");
    CHECK_MSG(ok.ok, "git pin entry must parse: " + [&]{ std::string s; for (const auto& e : ok.errors) s += e.message + "; "; return s; }());
    CHECK_EQ(ok.value.deps.count("fakelib"), 1u);
    CHECK_EQ(ok.value.deps["fakelib"], std::string("1.2.3"));
    CHECK_EQ(ok.value.git.count("gitdep"), 1u);
    if (ok.value.git.count("gitdep")) {
        CHECK_EQ(ok.value.git["gitdep"].url, std::string("file:///x/y.git"));
        CHECK_EQ(ok.value.git["gitdep"].rev, std::string("abc123"));
    }

    // The closed shape rejects every broken pin, positionally:
    struct reject_t { const char* name; std::string lock; } rejects[] = {
        {"missing-rev", R"JSON({"lockfileVersion": 1, "dependencies": {"g": {"url": "file:///x"}}})JSON"},
        {"missing-url", R"JSON({"lockfileVersion": 1, "dependencies": {"g": {"rev": "abc"}}})JSON"},
        {"unknown-member", R"JSON({"lockfileVersion": 1, "dependencies": {"g": {"url": "file:///x", "rev": "abc", "extra": 1}}})JSON"},
        {"rev-not-string", R"JSON({"lockfileVersion": 1, "dependencies": {"g": {"url": "file:///x", "rev": 123}}})JSON"},
        {"empty-url", R"JSON({"lockfileVersion": 1, "dependencies": {"g": {"url": "", "rev": "abc"}}})JSON"},
    };
    for (const auto& c : rejects) {
        const auto pr = vcpm::lockfile::parse(c.lock);
        CHECK_MSG(!pr.ok, std::string("git pin reject case '") + c.name + "' must die");
        CHECK_MSG(!pr.errors.empty(), std::string("git pin reject case '") + c.name + "' must diagnose");
    }

    // The deterministic write carries BOTH channels, sorted together: the
    // same model produces byte-identical output, forever.
    vcpm::lockfile::model m;
    m.deps = {{"fakelib", "1.2.3"}, {"zlib", "1.3#2"}};
    m.git = {{"gitdep", {"file:///x/y.git", "abc123", {}}},
             {"another", {"https://e/z.git", "deadbeef", {}}}};
    const std::string p1 = g_tmp + "/lock-git-1";
    const std::string p2 = g_tmp + "/lock-git-2";
    CHECK(vcpm::lockfile::write(fs::path(p1), m));
    CHECK(vcpm::lockfile::write(fs::path(p2), m));
    CHECK_EQ(read_file(p1), read_file(p2)); // determinism across channels
    auto back = vcpm::lockfile::parse(read_file(p1));
    CHECK_MSG(back.ok, "written lock parses back: " + [&]{ std::string s; for (const auto& e : back.errors) s += e.message + "; "; return s; }());
    CHECK_EQ(back.value.deps.count("fakelib"), 1u);
    CHECK_EQ(back.value.git.count("gitdep"), 1u);
    if (back.value.git.count("gitdep")) {
        CHECK_EQ(back.value.git["gitdep"].url, std::string("file:///x/y.git"));
        CHECK_EQ(back.value.git["gitdep"].rev, std::string("abc123"));
    }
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
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_lockfile");

    test_install_writes_lockfile();
    test_lockfile_is_deterministic();
    test_lockfile_pins_permissive_specs();
    test_lockfile_renders_port_version();
    test_pinning_degrades_without_registry();
    test_explicit_specs_resolve_against_version_db();
    test_explicit_specs_degrade_without_registry();
    test_corrupt_lockfile_fails_fast();
    test_lockfile_shape_is_validated();
    test_failed_install_keeps_the_lock();
    test_lockfile_tracks_manifest_evolution();
    test_no_deps_no_lockfile();
    test_lockfile_records_vcpkg_channel_only();
    test_git_pin_lock_shape();

    return harness::summary("test_lockfile");
}