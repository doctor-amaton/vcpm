// tests/test_system_first.cpp — V2.2: the system-first story beyond the
// install channel: PROVENANCE. The elevation-free query lane made visible:
// per-dep channel + version, reported without fetching, installing, or
// prompting.
//
// The laws pinned here:
//
//   1. ONE CHANNEL — the provenance's system branch mirrors the system-first
//      filter EXACTLY (libs-form + features are vcpkg-channel concepts a
//      host .pc cannot express). A dep the host resolves reports
//      "system <version>"; the rest report their real channel.
//   2. VERSIONS FROM EVIDENCE — the system version rides the host's own
//      pkg-config (--modversion); the vcpkg-channel version rides the lock
//      (the resolution history). Unpinned degrades honestly ("(unpinned)"),
//      never a fabricated version.
//   3. A REPORT, NOT A RESOLVER — doctor fetches nothing; the report is the
//      query lane's visible face, and it never blocks.
//
// The shim vcpkg is the dry-run oracle (doctor runs it); the fake host .pc
// is steered by PKG_CONFIG_PATH (the 0.15.62 hermetic idiom).

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house idiom)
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

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-sysfirst-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

// ---------------------------------------------------------------------------
// the fake-vcpkg shim: the dry-run oracle (doctor) + the install channel
// ---------------------------------------------------------------------------

static const char* k_shim_script = R"SHIM(#!/bin/bash
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
mkdir -p "$rec"
printf '%s\n' "$@" > "$rec/argv"
if [ -f vcpkg.json ]; then cp vcpkg.json "$rec/vcpkg.json"; fi
for t in ${SHIM_TRIPLETS:-x64-linux}; do
  mkdir -p "$PWD/vcpkg_installed/$t/include" "$PWD/vcpkg_installed/$t/lib/pkgconfig"
done
mkdir -p "$PWD/vcpkg_installed/vcpkg"
printf '{}\n' > "$PWD/vcpkg_installed/vcpkg/manifest-info.json"
printf 'pending\n' > "$PWD/vcpkg_installed/vcpkg/status"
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
    CHECK_MSG(!ec, "shim must be executable: " + ec.message());
    return dir;
}

static std::string shim_env(const std::string& shim_dir,
                            const std::string& record) {
    return "SHIM_RECORD=" + record + " PATH=" + shim_dir + ":$PATH ";
}

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// The host fixture: a fake host-provided .pc (sysdep 1.3.1), a manifest
// declaring sysdep + otherdep, and (optionally) a lock pinning otherdep.
static const char* k_manifest = R"JSON({
  "name": "sysfirst-prov",
  "deps": { "sysdep": "*", "otherdep": "*" }
})JSON";

static const char* k_lock = R"JSON({
  "lockfileVersion": 1,
  "dependencies": { "otherdep": "11.0.0" }
})JSON";

static std::string write_host_fixture(const std::string& root,
                                      const std::string& lock_json = "") {
    write_file(root + "/pcdir/sysdep.pc",
               "prefix=/usr\nName: sysdep\nDescription: host-provided dep\n"
               "Version: 1.3.1\nCflags:\nLibs:\n");
    write_file(root + "/vcpm.json", k_manifest);
    if (!lock_json.empty()) write_file(root + "/vcpm.lock", lock_json);
    return root;
}

// ---------------------------------------------------------------------------
// 1. doctor's provenance report
// ---------------------------------------------------------------------------

static void test_doctor_reports_provenance_per_dep() {
    std::string root = write_host_fixture(g_tmp + "/doc-prov", k_lock);
    std::string shim = make_shim(g_tmp + "/shim-docprov");
    std::string rec = g_tmp + "/rec-docprov";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed: " + r.out);
    // The system dep: channel + the host's own version.
    CHECK_MSG(r.out.find("sysdep: system 1.3.1") != std::string::npos,
              "the system dep must report its channel + version: " + r.out);
    // The vcpkg dep: channel + the lock's version (the resolution history).
    CHECK_MSG(r.out.find("otherdep: vcpkg 11.0.0") != std::string::npos,
              "the vcpkg dep must report its channel + lock version: " +
                  r.out);
}

static void test_doctor_provenance_unpinned_degrades_honestly() {
    // No lock: the vcpkg dep's version is NOT yet resolved. The report
    // degrades honestly — never a fabricated version.
    std::string root = write_host_fixture(g_tmp + "/doc-unpinned");
    std::string shim = make_shim(g_tmp + "/shim-docunp");
    std::string rec = g_tmp + "/rec-docunp";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed: " + r.out);
    CHECK_MSG(r.out.find("otherdep: vcpkg (unpinned)") != std::string::npos,
              "an unlocked vcpkg dep must degrade honestly: " + r.out);
    CHECK_MSG(r.out.find("otherdep: vcpkg 0.0.0") == std::string::npos,
              "never fabricate a version");
    // The system dep still reports (its version is a live probe, not history).
    CHECK_MSG(r.out.find("sysdep: system 1.3.1") != std::string::npos,
              "the system version is probed live, lock or no lock: " + r.out);
}

static void test_doctor_provenance_path_channel() {
    // The native (path) channel: consumed in place, reported as-is.
    std::string root = g_tmp + "/doc-path";
    write_file(root + "/sub/vcpm.json", R"JSON({"name": "sub"})JSON");
    write_file(root + "/vcpm.json",
               R"JSON({"name": "p", "deps": {"pathdep": {"path": "sub"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-docpath");
    std::string rec = g_tmp + "/rec-docpath";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed with a path dep: " + r.out);
    CHECK_MSG(r.out.find("pathdep: path") != std::string::npos,
              "the path dep must report its channel: " + r.out);
}

// ---------------------------------------------------------------------------
// 2. THE .pc -> PACKAGE BRIDGE (V2.2-R2): the elevation-free file-owner
// query names the providing package — or degrades with a note, never a
// silent empty. The tests assume the host's detected PM is pacman (the
// dogfood box: apt/dnf/dpkg/rpm absent, pacman present); the pacman shim
// shadows `command -v pacman`, so detection lands on the shim and the
// bridge's file-owner query rides it. Hermetic: no real package queried.
// ---------------------------------------------------------------------------

static const char* k_pacman_shim = R"SHIM(#!/bin/bash
if [ "$1" = "-Qo" ]; then
  if [ -n "${SHIM_PM_PROVIDER:-}" ]; then
    echo "$2 is owned by ${SHIM_PM_PROVIDER} 1.0-1"
    exit 0
  fi
  echo "error: No package owns $2" >&2
  exit 1
fi
exit 1
)SHIM";

// dpkg -S '<file>' -> "<pkg>: <file>" (the name rides before the first
// ':'). No SHIM_PM_PROVIDER: the unowned-file case — exit 1, no words.
static const char* k_dpkg_shim = R"SHIM(#!/bin/bash
if [ "$1" = "-S" ]; then
  if [ -n "${SHIM_PM_PROVIDER:-}" ]; then
    echo "${SHIM_PM_PROVIDER}: $2"
    exit 0
  fi
  exit 1
fi
exit 1
)SHIM";

// rpm -qf --qf '%{NAME}' '<file>' -> the bare name. No SHIM_PM_PROVIDER:
// the unowned case — exit 1, no words.
static const char* k_rpm_shim = R"SHIM(#!/bin/bash
if [ "$1" = "-qf" ]; then
  if [ -n "${SHIM_PM_PROVIDER:-}" ]; then
    echo "${SHIM_PM_PROVIDER}"
    exit 0
  fi
  exit 1
fi
exit 1
)SHIM";

// Writes the owner-query shim set (pacman + dpkg + rpm — EVERY native
// manager's file-owner query, so the bridge is pinnable on ANY host:
// detect_package_manager probes apt/dnf/pacman before brew, and the shim
// set answers whichever the host detects) + the vcpkg shim, as one
// executable dir; returns it.
static std::string make_bridge_shim(const std::string& dir) {
    write_file(dir + "/pacman", k_pacman_shim);
    write_file(dir + "/dpkg", k_dpkg_shim);
    write_file(dir + "/rpm", k_rpm_shim);
    write_file(dir + "/vcpkg", k_shim_script);
    std::error_code ec;
    for (const char* exe : {"pacman", "dpkg", "rpm", "vcpkg"})
        fs::permissions(dir + "/" + exe,
                        fs::perms::owner_read | fs::perms::owner_exec |
                            fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec,
                        ec);
    CHECK_MSG(!ec, "bridge shim must be executable: " + ec.message());
    return dir;
}

static void test_bridge_names_the_provider() {
    std::string root = write_host_fixture(g_tmp + "/bridge-prov");
    std::string shim = make_bridge_shim(g_tmp + "/shim-bridgeprov");
    std::string rec = g_tmp + "/rec-bridgeprov";
    // SHIM_PM_PROVIDER=fakepkg: the owner-query shim set (whichever
    // manager the host detects) answers with "fakepkg" in its own dialect.
    auto r = run("cd " + root + " && VCPKG_ROOT= SHIM_PM_PROVIDER=fakepkg " +
                 "SHIM_RECORD=" + rec + " PATH=" + shim + ":$PATH " +
                 "PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed: " + r.out);
    CHECK_MSG(r.out.find("sysdep: system 1.3.1 (provided by fakepkg)") !=
                  std::string::npos,
              "the bridge must name the providing package: " + r.out);
}

static void test_bridge_degrades_with_a_note() {
    std::string root = write_host_fixture(g_tmp + "/bridge-degrade");
    std::string shim = make_bridge_shim(g_tmp + "/shim-bridgedeg");
    std::string rec = g_tmp + "/rec-bridgedeg";
    // SHIM_PM_PROVIDER unset: every owner-query shim refuses (exit 1) —
    // the cold-files-db / unowned case. The report must note
    // the absence, never go silently empty, never fabricate a provider.
    auto r = run("cd " + root + " && VCPKG_ROOT= " +
                 "SHIM_RECORD=" + rec + " PATH=" + shim + ":$PATH " +
                 "PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed: " + r.out);
    CHECK_MSG(r.out.find("sysdep: system 1.3.1 (provider unknown)") !=
                  std::string::npos,
              "an unowned .pc must degrade with a note, never a silent "
              "empty: " +
                  r.out);
}

// ---------------------------------------------------------------------------
// 3. the install note carries the version (the same lane, install-time)
// ---------------------------------------------------------------------------

static void test_install_note_carries_system_version() {
    std::string root = write_host_fixture(g_tmp + "/inst-note");
    std::string shim = make_shim(g_tmp + "/shim-instnote");
    std::string rec = g_tmp + "/rec-instnote";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " install");
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    CHECK_MSG(r.out.find("(system 1.3.1)") != std::string::npos,
              "the system-first note must carry the version: " + r.out);
    CHECK_MSG(r.out.find("pkg-config channel only") != std::string::npos,
              "the note must still name the channel: " + r.out);
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // E2E tests cd into fixture dirs; a relative binary path would die
        // there. Canonicalize once, here, so every run() sees an absolute
        // path (house idiom).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_system_first");
    // Containment: hermetic probe-cache home (never the real ~/.vcpm).
    setenv("VCPM_CACHE_HOME", (g_tmp + "/cache").c_str(), 1);

    test_doctor_reports_provenance_per_dep();
    test_doctor_provenance_unpinned_degrades_honestly();
    test_doctor_provenance_path_channel();
    test_bridge_names_the_provider();
    test_bridge_degrades_with_a_note();
    test_install_note_carries_system_version();

    return harness::summary("test_system_first");
}