// tests/test_install.cpp — the contract: `vcpm install`, the vcpkg channel.
//
// The laws pinned here:
//
//   1. INSTALL IS THE CHANNEL — a manifest declaring top-level deps must not
//      build until `vcpm install` has landed them (the guard stays green
//      pre-install; this suite proves the post-install path).
//   2. VCPKG IS INVOKED, NOT REIMPLEMENTED — vcpm writes .dependencies/vcpkg.json,
//      runs `vcpkg install` with cwd .dependencies/, and propagates its exit code.
//      Tests use a fake-vcpkg shim on PATH: no network, no real vcpkg, honest
//      spies that record argv/cwd/env.
//   3. SEMANTICS IN, FLAGS OUT — version specs normalize (empty/`*` → bare name,
//      operator-prefixed passes through, bare version → `=version`). Raw flags
//      never appear in vcpm.json.
//   4. LINK FLAGS COME FROM PKG-CONFIG — post-install, `vcpm build` queries
//      pkg-config --cflags/--libs per top-level dep with PKG_CONFIG_PATH pointed
//      at .dependencies/installed/<triplet>/lib/pkgconfig, and bakes the answer
//      into the generated ninja text. The 80% trap (dumping include/lib dirs
//      blind) stays a trap: transitive defines and link order are pkg-config's job.
//   5. THE TRIPLET IS DISCOVERED, NOT ASSUMED — vcpkg picks the triplet; vcpm
//      scans for exactly one. Multiple triplets = honest error, never a guess.
//   6. ONLY .DEPENDENCIES IS TOUCHED — install creates/updates .dependencies/
//      and nothing else (the sacred clean law, enforced where it belongs).
//
// Magic numbers are evidence: every literal below is a claim the implementation
// must honor.

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <sys/wait.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (same house style as test_ninja.cpp)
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
    char tmpl[] = "/tmp/vcpm-v3-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    if (!d) return std::string();
    // THE REALPATH LAW: mkdtemp hands back the template's word (/tmp/...),
    // but getcwd() — what the recording shims capture — always answers the
    // RESOLVED path (/private/tmp/... on a Mac, where /tmp is a symlink).
    // Canonicalize once, here, so recorded paths and expected paths speak
    // the same dialect.
    std::error_code ec;
    const auto canon = fs::canonical(d, ec);
    return ec ? std::string(d) : canon.string();
}

static std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    size_t e = s.find_last_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    return s.substr(b, e - b + 1);
}

// ---------------------------------------------------------------------------
// the fake-vcpkg shim: records the invocation, fabricates a triplet tree
// ---------------------------------------------------------------------------
//
// The shim IS the vcpkg under test. It:
//   - records argv, cwd, and env into $SHIM_RECORD (the spy contract)
//   - copies the generated vcpkg.json out of its cwd (the normalization oracle)
//   - fabricates vcpkg_installed/<triplet>/ with a real .pc (prefix-absolute),
//     a real header, and a real static archive compiled with g++ — so the
//     post-install build links honestly through real pkg-config.
//   - enforces the real vcpkg contract: VCPKG_DEFAULT_BINARY_CACHE, when set,
//     MUST name an existing directory (real vcpkg exits 1 otherwise — a
//     shim that tolerates a missing cache dir is a lie we told ourselves).
// SHIM_TRIPLETS (default "x64-linux") controls which triplet dirs appear;
// SHIM_EXIT (default 0) controls the exit code.

static const char* k_shim_script = R"SHIM(#!/bin/bash
# the depend-info voice — handled SEPARATELY from install: NO
# recording (the install's argv/cwd/env record stays intact), NO tree
# fabrication. SHIM_DEPEND_INFO (when set) is emitted verbatim as the
# depend-info JSON closure; unset emits NOTHING, so the writer degrades
# honestly (the no-probeable-registry case). depend-info runs AFTER the
# install succeeds, so it can never clobber the install record.
if [ "$1" = "depend-info" ]; then
  if [ -n "${SHIM_DEPEND_INFO:-}" ]; then
    printf '%s' "$SHIM_DEPEND_INFO"
  fi
  exit 0
fi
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
triplets="${SHIM_TRIPLETS:-x64-linux}"
for t in $triplets; do
  root="$PWD/vcpkg_installed/$t"
  mkdir -p "$root/include" "$root/lib/pkgconfig"
  printf '#pragma once\nint fakelib_double(int);\n' > "$root/include/fakelib.h"
  printf 'prefix=%s\nName: fakelib\nDescription: fake dependency for vcpm tests\nVersion: 1.0.0\nCflags: -I${prefix}/include\nLibs: -L${prefix}/lib -lfakelib\n' "$root" > "$root/lib/pkgconfig/fakelib.pc"
  src="$(mktemp)"
  printf '#include "fakelib.h"\nint fakelib_double(int x) { return x * 2; }\n' > "$src"
  obj="$(mktemp)"
  g++ -x c++ -c "$src" -I"$root/include" -o "$obj"
  ar rcs "$root/lib/libfakelib.a" "$obj"
  rm -f "$src" "$obj"
done
# Real vcpkg (2026-11-30) drops a METADATA dir
# beside the triplet dirs: vcpkg_installed/vcpkg/{status,manifest-info.json,...}.
# It is NOT a triplet: vcpm's scan must count prefixes (include/ or lib/),
# not directory entries. The shim lies the same lie reality tells.
mkdir -p "$PWD/vcpkg_installed/vcpkg"
printf '{}\n' > "$PWD/vcpkg_installed/vcpkg/manifest-info.json"
if [ -n "${SHIM_STATUS:-}" ]; then
  printf '%s' "$SHIM_STATUS" > "$PWD/vcpkg_installed/vcpkg/status"
else
  printf 'pending\n' > "$PWD/vcpkg_installed/vcpkg/status"
fi
exit "${SHIM_EXIT:-0}"
)SHIM";

// Writes the shim as $1/vcpkg, executable. Returns the shim dir.
static std::string make_shim(const std::string& dir) {
    write_file(dir + "/vcpkg", k_shim_script);
    std::error_code ec;
    // 0755: the script must be READable too — the kernel execs a shebang
    // script as `/bin/bash <script>`, and bash opens it for reading.
    fs::permissions(dir + "/vcpkg",
                    fs::perms::owner_read | fs::perms::owner_exec |
                        fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    ec);
    CHECK_MSG(!ec, "shim must be made executable: " + ec.message());
    return dir;
}

// The env prefix that puts the shim on PATH and points it at a record dir.
static std::string shim_env(const std::string& shim_dir,
                            const std::string& record) {
    return "SHIM_RECORD=" + record + " PATH=" + shim_dir + ":$PATH ";
}

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// Normalization oracle: one dep per version-spec shape.
static const char* k_manifest_norm_specs = R"JSON({
  "name": "norm-fixture",
  "deps": {
    "fakelib": "*",
    "empty": "",
    "pinned": "=1.2.3",
    "caret": "^2.0.0",
    "tilde": "~0.1.0",
    "gt": ">1.0",
    "bare": "1.0.0"
  }
})JSON";

// The full fixture (static lib + app + test) plus a top-level vcpkg dep.
static const char* k_manifest_extdep = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/*.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "static"
    },
    "demo": {
      "type": "app",
      "src": ["app/*.cpp"],
      "deps": ["mathlib"]
    }
  },
  "deps": { "fakelib": "*" },
  "scripts": { "start": "./.build/bin/demo" }
})JSON";

static const char* k_add_hpp = "#pragma once\nint add(int, int);\n";
static const char* k_add_cpp =
    "#include \"add.hpp\"\nint add(int a, int b) { return a + b; }\n";

static const char* k_main_cpp =
    "#include \"add.hpp\"\n"
    "#include <fakelib.h>\n"
    "#include <cstdio>\n"
    "int main() {\n"
    "  std::printf(\"demo: add(2,3)=%d fake=%d\\n\", add(2, 3),\n"
    "              fakelib_double(add(2, 3)));\n"
    "  return 0;\n"
    "}\n";

// Writes the e2e fixture tree under root.
static void make_extdep_fixture(const std::string& root) {
    write_file(root + "/src/mathlib/add.hpp", k_add_hpp);
    write_file(root + "/src/mathlib/add.cpp", k_add_cpp);
    write_file(root + "/app/main.cpp", k_main_cpp);
    write_file(root + "/vcpm.json", k_manifest_extdep);
}

// ---------------------------------------------------------------------------
// 1. CLI surface
// ---------------------------------------------------------------------------

static void test_install_help_documents_verb() {
    auto r = run(g_vcpm + " --help");
    CHECK_EQ(r.code, 0);
    CHECK_MSG(r.out.find("install") != std::string::npos,
              "help must document the install verb, got: " + r.out);
}

static void test_install_missing_manifest_fails() {
    auto r = run(g_vcpm + " install " + g_tmp + "/nosuch-manifest.json");
    CHECK_MSG(r.code != 0, "install with a missing manifest must fail");
    CHECK_MSG(r.out.find("nosuch-manifest.json") != std::string::npos,
              "the diagnostic must name the file");
}

static void test_install_without_deps_never_spawns_vcpkg() {
    // No deps → nothing to install → vcpkg must NOT be spawned. (npm install
    // with no deps succeeds; vcpm install with no deps must too.)
    std::string root = g_tmp + "/no-deps";
    write_file(root + "/vcpm.json", R"JSON({"name": "f"})JSON");
    std::string shim = make_shim(g_tmp + "/shim-nodeps");
    auto r = run("cd " + root + " && " + shim_env(shim, g_tmp + "/rec-nodeps") +
                 " " + g_vcpm + " install");
    CHECK_EQ(r.code, 0);
    CHECK_MSG(!file_exists(g_tmp + "/rec-nodeps/argv"),
              "install without deps must not invoke vcpkg at all");
}

// ---------------------------------------------------------------------------
// 2. The invocation contract (argv / cwd / env)
// ---------------------------------------------------------------------------

static void test_install_invokes_vcpkg_with_recorded_contract() {
    std::string root = g_tmp + "/contract";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "deps": { "fakelib": "*" }
})JSON");
    std::string shim = make_shim(g_tmp + "/shim-contract");
    std::string rec = g_tmp + "/rec-contract";
    auto r = run("cd " + root + " && " + shim_env(shim, rec) + " " + g_vcpm +
                 " install");
    CHECK_MSG(r.code == 0, "vcpm install must succeed: " + r.out);
    CHECK(file_exists(rec + "/argv"));
    CHECK(file_exists(rec + "/cwd"));
    CHECK(file_exists(rec + "/env"));
    CHECK_MSG(trim(read_file(rec + "/argv")) == "install",
              "vcpm must run `vcpkg install`, argv was: " + read_file(rec + "/argv"));
    CHECK_MSG(trim(read_file(rec + "/cwd")) == root + "/.dependencies",
              "vcpkg's cwd must be the project .dependencies dir, was: " +
                  read_file(rec + "/cwd"));
    // The binary cache must be project-local under .dependencies/.
    std::string env = read_file(rec + "/env");
    std::string want = "VCPKG_DEFAULT_BINARY_CACHE=" + root + "/.dependencies/binary-cache";
    CHECK_MSG(env.find(want + "\n") != std::string::npos,
              "VCPKG_DEFAULT_BINARY_CACHE must point at .dependencies/binary-cache, env has: " + env);
    // ...and it must EXIST by the time vcpkg runs: real vcpkg exits 1 on a
    // missing cache dir, so vcpm must create it before spawning vcpkg.
    std::error_code ec;
    CHECK_MSG(fs::is_directory(root + "/.dependencies/binary-cache", ec),
              "vcpm must create the binary cache dir before invoking vcpkg: " + ec.message());
    // Sacred law: install touches .dependencies/ and nothing else. It must not
    // build (no .build/) and must not leave the source tree modified.
    CHECK_MSG(!file_exists(root + "/.build"),
              "install must not build; no .build/ may appear");
    CHECK(file_exists(root + "/vcpm.json"));
}

static void test_install_propagates_vcpkg_exit_code() {
    std::string root = g_tmp + "/exit-code";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "deps": { "fakelib": "*" }
})JSON");
    std::string shim = make_shim(g_tmp + "/shim-exit");
    std::string rec = g_tmp + "/rec-exit";
    auto r = run("cd " + root + " && SHIM_EXIT=3 " + shim_env(shim, rec) +
                 " " + g_vcpm + " install");
    CHECK_EQ(r.code, 3);
    auto r2 = run("cd " + root + " && SHIM_EXIT=1 " + shim_env(shim, rec) +
                  " " + g_vcpm + " install");
    CHECK_MSG(r2.code != 0, "a failing vcpkg must fail install");
}

// ---------------------------------------------------------------------------
// 3. The generated .dependencies/vcpkg.json: version-spec normalization
// ---------------------------------------------------------------------------
//
// The oracle: the shim copies the generated vcpkg.json out of its cwd. The
// shape vcpm writes is vcpm's choice; the DEPENDENCIES it declares must follow
// the normalization law: empty/`*` → bare name, operator-prefixed → through,
// bare version → `=version`.

static std::vector<std::string> recorded_deps(const std::string& rec) {
    std::string text = read_file(rec + "/vcpkg.json");
    std::vector<std::string> out;
    try {
        auto j = nlohmann::json::parse(text);
        if (j.contains("dependencies") && j["dependencies"].is_array()) {
            for (const auto& d : j["dependencies"])
                if (d.is_string()) out.push_back(d.get<std::string>());
        }
    } catch (const std::exception&) {
        CHECK_MSG(false, "the generated vcpkg.json must be valid JSON: " + text);
    }
    std::sort(out.begin(), out.end());
    return out;
}

static std::string join_spaced(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& d : v) s += d + " ";
    return s;
}

static void test_install_normalizes_version_specs() {
    std::string root = g_tmp + "/norm-specs";
    write_file(root + "/vcpm.json", k_manifest_norm_specs);
    std::string shim = make_shim(g_tmp + "/shim-norm");
    std::string rec = g_tmp + "/rec-norm";
    // The `name@spec` string wire form is DEAD — vcpkg rejects it
    // outright. Explicit specs resolve against the
    // version DB; with no probeable registry (this run is hermetic:
    // VCPKG_ROOT= empty) they degrade to bare names + an honest note.
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "vcpm install must succeed: " + r.out);
    std::vector<std::string> got = recorded_deps(rec);
    std::vector<std::string> want = {
        "bare", "caret", "empty", "fakelib", "gt", "pinned", "tilde",
    };
    std::sort(want.begin(), want.end());
    CHECK_MSG(got == want,
              "generated vcpkg.json dependencies mismatch\n  got:  " +
                  join_spaced(got) + "\n  want: " + join_spaced(want));
    // The honest degradation note: no probeable registry (VCPKG_ROOT) to
    // pin against — explicit specs ride bare, never a silent failure.
    CHECK_MSG(r.out.find("no probeable registry") != std::string::npos,
              "the degrade note must name the unprobeable registry: " + r.out);
}

// ---------------------------------------------------------------------------
// 3b. THE SYSTEM-FIRST SLICE (V2.2's first piece): a string dep the host's
// pkg-config resolves rides the pkg-config channel ONLY — vcpm never asks
// vcpkg for a port the host already provides (the curl case: the port is
// `curl`, the module is `libcurl`, the host has it). A dep the host cannot
// resolve rides vcpkg. The probe is the host's own pkg-config — environment
// as-is; the test steers it with PKG_CONFIG_PATH (hermetic: no real port
// needed). libs-form deps are exempt (they ARE the vcpkg channel).
// ---------------------------------------------------------------------------

static void test_install_system_first_skips_host_resolvable() {
    std::string root = g_tmp + "/sys-first";
    std::string pcdir = g_tmp + "/sys-first-pc";
    fs::create_directories(pcdir);
    // A fake host-provided .pc: the probe must find this, and only this.
    write_file(pcdir + "/sysdep.pc",
               "prefix=/usr\nName: sysdep\nDescription: host-provided dep\n"
               "Version: 1.0.0\nCflags:\nLibs:\n");
    write_file(root + "/vcpm.json",
               R"JSON({"name": "sysfirst", "deps": {"sysdep": "*", "otherdep": "*"}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-sysfirst");
    std::string rec = g_tmp + "/rec-sysfirst";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + pcdir + " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "vcpm install must succeed: " + r.out);
    std::vector<std::string> got = recorded_deps(rec);
    std::vector<std::string> want = {"otherdep"};
    CHECK_MSG(got == want,
              "system-first: host-resolvable sysdep must be filtered, otherdep "
              "must ride vcpkg\n  got:  " +
                  join_spaced(got) + "\n  want: " + join_spaced(want));
    // The honest note speaks in the name filter's voice.
    CHECK_MSG(r.out.find("pkg-config channel only") != std::string::npos,
              "the skip note must be honest: " + r.out);
}

// ---------------------------------------------------------------------------
// 3c. LOCK HYGIENE (V2.2's second piece): the lock records ONLY vcpkg-channel
// deps. A system-first dep (the host's pkg-config resolves it) must NEVER
// ride the lock — even when vcpkg's status file knows it from a past
// install. The lock is the RESOLUTION history, and the resolution is the
// SYSTEM channel now: pinning it would claim a vcpkg provenance that never
// happened. The two writers (the generated manifest, the lock) must see ONE
// channel, never two that can drift.
// ---------------------------------------------------------------------------

static void test_install_lock_hygiene_system_deps_never_ride() {
    std::string root = g_tmp + "/lock-hygiene";
    std::string pcdir = g_tmp + "/lock-hygiene-pc";
    fs::create_directories(pcdir);
    // A fake host-provided .pc: sysdep is the host's, otherdep is not.
    write_file(pcdir + "/sysdep.pc",
               "prefix=/usr\nName: sysdep\nDescription: host-provided dep\n"
               "Version: 1.0.0\nCflags:\nLibs:\n");
    write_file(root + "/vcpm.json",
               R"JSON({"name": "lockhy", "deps": {"sysdep": "*", "otherdep": "*"}})JSON");
    // The status file knows BOTH deps (a past install's evidence). The lock
    // must pin only otherdep — sysdep resolved via the system channel.
    const std::string status =
        "Package: sysdep\nVersion: 1.0.0\n\n"
        "Package: otherdep\nVersion: 2.0.0\n";
    std::string shim = make_shim(g_tmp + "/shim-lockhy");
    std::string rec = g_tmp + "/rec-lockhy";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + pcdir + " SHIM_STATUS='" + status +
                 "' " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "vcpm install must succeed: " + r.out);
    // The lock: otherdep pinned, sysdep ABSENT.
    auto lock = nlohmann::json::parse(read_file(root + "/vcpm.lock"),
                                      nullptr, false);
    CHECK_MSG(lock.is_object(), "the lock must be valid JSON");
    if (lock.is_object()) {
        CHECK_MSG(lock.contains("dependencies") &&
                      lock["dependencies"].contains("otherdep"),
                  "the lock must pin the vcpkg-channel dep: " + lock.dump());
        CHECK_MSG(!lock.contains("dependencies") ||
                      !lock["dependencies"].contains("sysdep"),
                  "the lock must NOT pin the system-resolved dep: " +
                      lock.dump());
    }
    // The generated manifest tells the same truth (one channel, never two).
    std::vector<std::string> got = recorded_deps(rec);
    std::vector<std::string> want = {"otherdep"};
    CHECK_MSG(got == want,
              "generated vcpkg.json must carry only otherdep: " +
                  join_spaced(got));
}

// ---------------------------------------------------------------------------
// 4. Triplet policy: discovery, symlink normalization, idempotence
// ---------------------------------------------------------------------------

static void test_install_triplet_symlink_is_idempotent() {
    std::string root = g_tmp + "/triplet";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-triplet");
    std::string rec = g_tmp + "/rec-triplet";
    auto r1 = run("cd " + root + " && " + shim_env(shim, rec) + " " + g_vcpm +
                  " install");
    CHECK_MSG(r1.code == 0, "vcpm install must succeed: " + r1.out);
    // .dependencies/installed/<triplet> must be a symlink into vcpkg_installed/
    std::error_code ec;
    CHECK_MSG(fs::is_symlink(root + "/.dependencies/installed/x64-linux", ec),
              "installed/<triplet> must be a symlink; ec=" + ec.message());
    ec.clear();
    auto target = fs::read_symlink(root + "/.dependencies/installed/x64-linux", ec);
    CHECK_MSG(target.string().find("vcpkg_installed/x64-linux") !=
                  std::string::npos,
              "the symlink must point at vcpkg_installed/x64-linux, got: " +
                  target.string());
    // ...and the tree must be readable through it
    CHECK(file_exists(root + "/.dependencies/installed/x64-linux/lib/pkgconfig/fakelib.pc"));
    CHECK(file_exists(root + "/.dependencies/installed/x64-linux/lib/libfakelib.a"));
    // Idempotence: a second install must not explode on existing state.
    auto r2 = run("cd " + root + " && " + shim_env(shim, rec) + " " + g_vcpm +
                  " install");
    CHECK_MSG(r2.code == 0, "install must be idempotent: " + r2.out);
    CHECK(file_exists(root + "/.dependencies/installed/x64-linux/lib/pkgconfig/fakelib.pc"));
}

static void test_install_multiple_triplets_fails_honestly() {
    // vcpkg decides the triplet; when the tree holds more than one, vcpm must
    // not guess. Honest error, naming the problem.
    std::string root = g_tmp + "/multi-triplet";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-multi");
    std::string rec = g_tmp + "/rec-multi";
    auto r = run("cd " + root + " && SHIM_TRIPLETS='x64-linux arm64-linux' " +
                 shim_env(shim, rec) + " " + g_vcpm + " install");
    CHECK_MSG(r.code != 0, "multiple triplets must be an honest error");
    CHECK_MSG(r.out.find("triplet") != std::string::npos,
              "the diagnostic must name the triplet problem, got: " + r.out);
}

// ---------------------------------------------------------------------------
// 5. Pure emitter: external dep flags as the defaulted 4th param
// ---------------------------------------------------------------------------

static vcpm::ninja::toolchain gcc_toolchain() {
    return vcpm::ninja::toolchain{"gcc", "gcc", "g++", "ar"};
}

static void test_emit_external_dep_flags_pure() {
    // Sources must exist on disk: the emitter globs at generation time.
    std::string root = g_tmp + "/emit-ext";
    write_file(root + "/src/mathlib/add.hpp", k_add_hpp);
    write_file(root + "/src/mathlib/add.cpp", k_add_cpp);
    write_file(root + "/app/main.cpp", k_main_cpp);
    auto vr = vcpm::manifest::validate(k_manifest_extdep, "vcpm.json");
    CHECK(vr.ok);
    std::map<std::string, vcpm::ninja::external_dep_flags> ext;
    ext["fakelib"] =
        vcpm::ninja::external_dep_flags{"-I/fake/inc", "-L/fake/lib -lfakelib"};
    auto r1 = vcpm::ninja::emit(vr.manifest, gcc_toolchain(), fs::path(root), ext);
    CHECK(r1.ok);
    // cflags reach every target's cppflags
    CHECK_MSG(r1.text.find("-I/fake/inc") != std::string::npos,
              "external cflags must reach cppflags");
    // libs ride the link edge's ldflags — after the internal archives (order
    // is semantic: objects, internal deps, then the outside world)
    CHECK_MSG(r1.text.find("-L/fake/lib -lfakelib") != std::string::npos,
              "external libs must ride ldflags");
    auto pos_a = r1.text.find(".build/bin/libmathlib.a");
    auto pos_l = r1.text.find("-lfakelib");
    CHECK(pos_a != std::string::npos && pos_l != std::string::npos && pos_a < pos_l);
    // Determinism: same input → same bytes
    auto r2 = vcpm::ninja::emit(vr.manifest, gcc_toolchain(), fs::path(root), ext);
    CHECK(r1.text == r2.text);
    // Back-compat: the 3-arg call must still compile and produce flag-free text
    auto r3 = vcpm::ninja::emit(vr.manifest, gcc_toolchain(), fs::path(root));
    CHECK_MSG(r3.ok && r3.text.find("-lfakelib") == std::string::npos,
              "3-arg emit must still work (defaulted param)");
}

// ---------------------------------------------------------------------------
// 6. E2E: install → build → run, through REAL pkg-config and REAL ninja
// ---------------------------------------------------------------------------

static void test_e2e_install_build_run() {
    std::string root = g_tmp + "/e2e-full";
    make_extdep_fixture(root);
    std::string shim = make_shim(g_tmp + "/shim-e2e");
    std::string rec = g_tmp + "/rec-e2e";
    auto i = run("cd " + root + " && " + shim_env(shim, rec) + " " + g_vcpm +
                 " install");
    CHECK_MSG(i.code == 0, "vcpm install must succeed: " + i.out);
    auto b = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(b.code == 0, "post-install build must succeed: " + b.out);
    CHECK(file_exists(root + "/.build/bin/demo"));
    auto d = run(root + "/.build/bin/demo");
    CHECK_MSG(d.code == 0, "the built binary must run: " + d.out);
    CHECK_MSG(d.out.find("demo: add(2,3)=5 fake=10") != std::string::npos,
              "the binary must link fakelib via pkg-config-derived flags: " + d.out);
    // The generated ninja text must carry the pkg-config answer, not folklore.
    std::string text = read_file(root + "/.build/build.ninja");
    CHECK_MSG(text.find("-lfakelib") != std::string::npos,
              "build.ninja must carry -lfakelib");
    CHECK_MSG(text.find("vcpkg_installed/x64-linux/include") != std::string::npos,
              "build.ninja must carry the pkg-config include dir");
    // Determinism: regeneration is byte-identical
    auto b2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(b2.code == 0, "second build must succeed: " + b2.out);
    CHECK_MSG(text == read_file(root + "/.build/build.ninja"),
              "generated build.ninja must be byte-identical across runs");
}

static void test_e2e_archive_replacement_relinks() {
    // The staleness law, end to end: vcpkg lands a NEW libfakelib.a after
    // the first build. The second build must relink the demo against it.
    // Ninja cannot see -lfakelib as an input unless the link edge records
    // what the linker actually opened — otherwise "no work to do" is a lie
    // and the stale binary ships. This is the diesel incident, inverted:
    // there the archive changed under a blind ninja; here the test
    // IS the archive replacement, and the binary must follow.
    std::string root = g_tmp + "/e2e-stale";
    make_extdep_fixture(root);
    std::string shim = make_shim(g_tmp + "/shim-stale");
    std::string rec = g_tmp + "/rec-stale";
    auto i = run("cd " + root + " && " + shim_env(shim, rec) + " " + g_vcpm +
                 " install");
    CHECK_MSG(i.code == 0, "install must succeed: " + i.out);
    auto b1 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(b1.code == 0, "first build must succeed: " + b1.out);
    auto d1 = run(root + "/.build/bin/demo");
    CHECK_MSG(d1.out.find("fake=10") != std::string::npos,
              "first build links the original archive: " + d1.out);

    // Pin the mechanism: the link depfile must name the resolved archive.
    std::string depfile = root + "/.build/bin/demo.link.d";
    CHECK_MSG(file_exists(depfile), "the link depfile must exist");
    std::string dtxt = read_file(depfile);
    CHECK_MSG(dtxt.find("libfakelib.a") != std::string::npos,
              "the link depfile must record the resolved archive, got: " + dtxt);

    // Replace the archive under the linker's feet: x*2 becomes x*3.
    write_file(root + "/stale_fakelib.cpp",
               "#include \"fakelib.h\"\nint fakelib_double(int x) { return x * 3; }\n");
    auto rep = run("cd " + root + " && g++ -x c++ -c stale_fakelib.cpp" +
                   " -I" + root + "/.dependencies/installed/x64-linux/include" +
                   " -o stale_fakelib.o &&" +
                   " rm -f .dependencies/installed/x64-linux/lib/libfakelib.a &&" +
                   " ar rcs .dependencies/installed/x64-linux/lib/libfakelib.a" +
                   " stale_fakelib.o &&" +
                   " rm -f stale_fakelib.o stale_fakelib.cpp");
    CHECK_MSG(rep.code == 0, "archive replacement must succeed: " + rep.out);

    auto b2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(b2.code == 0, "second build must succeed: " + b2.out);
    auto d2 = run(root + "/.build/bin/demo");
    CHECK_MSG(d2.out.find("fake=15") != std::string::npos,
              "a replaced archive must force a relink — silent stale binaries"
              " are the failure class this law exists to kill: " + d2.out);

    // The mechanism must not dirty-loop: a third build is a clean no-op.
    auto b3 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(b3.code == 0, "third build must succeed: " + b3.out);
    CHECK_MSG(b3.out.find("no work to do") != std::string::npos,
              "third build must be a clean no-op, got: " + b3.out);
}

// ---------------------------------------------------------------------------
// The install-time graph cache — depend-info's closure, normalized
// ---------------------------------------------------------------------------
//
// After a SUCCESSFUL install, vcpm runs `vcpkg depend-info --format=json`
// (manifest mode: cwd .dependencies/, NO port args — per-port args die in
// manifest mode, the bare form resolves the generated manifest's OWN full
// transitive closure) and normalizes it into
// .dependencies/vcpm-graph.json — the artifact the license gate +
// full-closure SBOM read: {"graphVersion":1,"packages":{name:{version,license,deps}}}.
// THE HONOR LAW: depend-info needs a probeable registry (VCPKG_ROOT); when it
// is absent the call fails and the writer degrades honestly — NO cache, NO
// fabricated edges, the install STILL succeeds.

// The depend-info JSON the shim emits (SHIM_DEPEND_INFO): a two-package
// closure, fakelib -> subdep, exercising the object-form dependencies that
// real vcpkg emits ({"name":...,"triplet":...,"host":...}).
static const char* k_di_json =
    R"JSON({"fakelib:x64-linux":{"name":"fakelib","version":"1.0.0","port-version":0,"license":"MIT","dependencies":[{"name":"subdep","triplet":"x64-linux","host":false}]},"subdep:x64-linux":{"name":"subdep","version":"2.0.0","port-version":0,"license":"BSD-2-Clause","dependencies":[]}})JSON";

static void test_install_writes_graph_cache() {
    std::string root = g_tmp + "/graph-cache";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "deps": { "fakelib": "*" }
})JSON");
    std::string shim = make_shim(g_tmp + "/shim-graphcache");
    std::string rec = g_tmp + "/rec-graphcache";
    auto r = run("cd " + root + " && SHIM_DEPEND_INFO='" + k_di_json + "' " +
                 shim_env(shim, rec) + " " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "vcpm install must succeed: " + r.out);
    std::string cache_path = root + "/.dependencies/vcpm-graph.json";
    CHECK_MSG(file_exists(cache_path),
              "install must write the graph cache after depend-info: " + r.out);
    if (!file_exists(cache_path)) return;
    auto cj = nlohmann::json::parse(read_file(cache_path), nullptr, false);
    CHECK_MSG(!cj.is_discarded(), "the graph cache must be valid JSON");
    if (cj.is_discarded()) return;
    CHECK_MSG(cj.contains("graphVersion") && cj["graphVersion"] == 1,
              "the graph cache must carry graphVersion 1");
    CHECK_MSG(cj.contains("packages") && cj["packages"].is_object(),
              "the graph cache must carry a packages object");
    if (!cj.contains("packages") || !cj["packages"].is_object()) return;
    const auto& pkgs = cj["packages"];
    CHECK_MSG(pkgs.contains("fakelib") && pkgs.contains("subdep"),
              "the graph cache must carry BOTH closure packages");
    if (pkgs.contains("fakelib")) {
        const auto& fl = pkgs["fakelib"];
        CHECK_MSG(fl.contains("version") && fl["version"] == "1.0.0",
                  "fakelib's version must ride from depend-info");
        CHECK_MSG(fl.contains("license") && fl["license"] == "MIT",
                  "fakelib's license must ride from depend-info");
        CHECK_MSG(fl.contains("deps") && fl["deps"].is_array() &&
                      fl["deps"].size() == 1 && fl["deps"][0] == "subdep",
                  "fakelib's deps must name subdep (object-form dependency)");
    }
    if (pkgs.contains("subdep")) {
        const auto& sd = pkgs["subdep"];
        CHECK_MSG(sd.contains("version") && sd["version"] == "2.0.0",
                  "subdep's version must ride from depend-info");
        CHECK_MSG(sd.contains("license") && sd["license"] == "BSD-2-Clause",
                  "subdep's license must ride from depend-info");
        CHECK_MSG(sd.contains("deps") && sd["deps"].is_array() &&
                      sd["deps"].empty(),
                  "subdep (a leaf) must carry an empty deps array");
    }
    // The install record must SURVIVE the depend-info call: the writer runs
    // depend-info AFTER install, and the depend-info voice must not clobber
    // the install's argv record (the contract the suite already pins).
    CHECK_MSG(trim(read_file(rec + "/argv")) == "install",
              "depend-info must not clobber the install record, argv was: " +
                  read_file(rec + "/argv"));
}

static void test_install_graph_cache_degrades_honestly() {
    std::string root = g_tmp + "/graph-cache-degrade";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "deps": { "fakelib": "*" }
})JSON");
    std::string shim = make_shim(g_tmp + "/shim-graphdegrade");
    std::string rec = g_tmp + "/rec-graphdegrade";
    // NO SHIM_DEPEND_INFO: the depend-info voice emits NOTHING — the honest
    // no-probeable-registry case. The writer must degrade, never fabricate.
    auto r = run("cd " + root + " && " + shim_env(shim, rec) + " " + g_vcpm +
                 " install");
    CHECK_MSG(r.code == 0,
              "a depend-info failure must NOT fail the install: " + r.out);
    CHECK_MSG(!file_exists(root + "/.dependencies/vcpm-graph.json"),
              "no probeable registry must degrade to NO cache — a fabricated "
              "edge is the failure class the honor law exists to kill");
    // The install itself still completed: the record proves vcpkg ran.
    CHECK_MSG(file_exists(rec + "/argv"),
              "the install must still run vcpkg even when depend-info degrades");
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // E2E tests cd into fixture dirs; a relative binary path would die
        // there. Canonicalize once, here, so every run() sees an absolute path.
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_install");
    // Containment: hermetic probe-cache home (never the real ~/.vcpm).
    setenv("VCPM_CACHE_HOME", (g_tmp + "/cache").c_str(), 1);

    // 1. CLI surface
    test_install_help_documents_verb();
    test_install_missing_manifest_fails();
    test_install_without_deps_never_spawns_vcpkg();

    // 2. invocation contract
    test_install_invokes_vcpkg_with_recorded_contract();
    test_install_propagates_vcpkg_exit_code();

    // 3. version-spec normalization
    test_install_normalizes_version_specs();
    test_install_system_first_skips_host_resolvable();
    test_install_lock_hygiene_system_deps_never_ride();

    // 4. triplet policy
    test_install_triplet_symlink_is_idempotent();
    test_install_multiple_triplets_fails_honestly();

    // 5. pure emitter
    test_emit_external_dep_flags_pure();

    // 6. e2e
    test_e2e_install_build_run();
    test_e2e_archive_replacement_relinks();

    // 7. the install-time graph cache
    test_install_writes_graph_cache();
    test_install_graph_cache_degrades_honestly();

    return harness::summary("test_install");
}