// tests/test_v6_sysdeps.cpp — the V6 contract: vcpkg hides OS prerequisites,
// vcpm sees through the resolved graph.
//
// WHY THIS EXISTS (Commander's doctrine, 2026-12-13): vcpkg intentionally does
// NOT model OS-level packages in vcpkg.json. A top-level port hides transitive
// host build requirements — sdl3 silently pulls libx11 → libxcb →
// pthread-stubs → vcpkg-make (GNU Autotools), which needs autoconf-archive's
// AX_CHECK_COMPILE_FLAG plus libtool and X11/OpenGL headers. Scraping m4 stderr
// mid-build is fragile; resolving the full plan up front and probing the host is
// the honest path. The knowledge table maps GRAPH FEATURES (resolved port names)
// → host CAPABILITIES → probe commands → distro-specific one-liners. Zero
// product knowledge in the schema: the table IS the knowledge, data-driven.
//
// R1 (this file) pins the two pure laws before any CLI exists:
//   1. TRIGGER RESOLUTION — a plan port triggers its capability; a port that is
//      pure CMake/header-only (fmt) triggers ZERO OS checks.
//   2. ONE PORT, MANY CAPABILITIES — `angle` triggers both python-build and
//      bison-flex; resolution is per-capability, never first-match-wins.
//
// R4 adds the `systemDependencies` schema field (Commander's rulings,
// 2026-12-13): string entries must name a knowledge-table capability; object
// entries {name, <pm>: pkg} are probed through the DETECTED manager's
// installed-query; entries whose PM key is absent on the host are silently
// skipped; declared capabilities dedupe with graph-triggered ones. The field
// name itself is camelCase — the multi-word-entry law.
//
// Magic numbers are evidence: every port name below is a claim the table honors.

#include "vcpm/caps_cache.hpp"
#include "vcpm/hostdeps.hpp"
#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <sys/stat.h>
#include <sys/wait.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

// Capability names, sorted — resolution order is an implementation detail; the
// SET of triggered capabilities is the contract.
static std::vector<std::string> names_of(
    const std::vector<vcpm::hostdeps::Capability>& caps) {
    std::vector<std::string> names;
    for (const auto& c : caps) names.push_back(c.name);
    std::sort(names.begin(), names.end());
    return names;
}

// ---------------------------------------------------------------------------
// host stubbing — the milestone's "stubbed PATH / aclocal / pkg-config"
// ---------------------------------------------------------------------------
//
// The prober runs real shell commands through /bin/sh, inheriting the process
// environment. So a test that controls PATH controls EXACTLY what the prober
// sees: fabricate the tools a capability needs (or pointedly omit them) and the
// probe result follows. No injection seam, no mocked internals — the real
// check_command()/run_check() path, observed through a controlled host.

static std::string g_stub_bin; // per-test fabricated tool directory
static std::string g_stub_root;

static void make_stub_root() {
    char tmpl[] = "/tmp/vcpm-v6-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    g_stub_root = d ? std::string(d) : std::string();
    g_stub_bin = g_stub_root + "/bin";
    fs::create_directories(g_stub_bin);
    // R5 containment: the probe cache is USER-level by design, but tests never
    // write the real ~/.vcpm — every test in this suite gets a hermetic cache
    // home under its own mkdtemp root.
    setenv("VCPM_CACHE_HOME", (g_stub_root + "/cache").c_str(), 1);
    // Hermeticity law: shim env never leaks BETWEEN tests. Every test sets the
    // vars it needs after this call; a stale SHIM_PLAN from an earlier test
    // would silently feed a later test the wrong plan (proven the hard way in
    // R5 — the suite went red for exactly this reason).
    unsetenv("SHIM_PLAN");
    unsetenv("SHIM_RECORD");
    unsetenv("PKG_HAVE");
}

static void write_exec(const std::string& path, const std::string& body) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << body;
    out.close();
    std::error_code ec;
    fs::permissions(path,
                    fs::perms::owner_read | fs::perms::owner_write |
                        fs::perms::owner_exec | fs::perms::group_read |
                        fs::perms::group_exec | fs::perms::others_read |
                        fs::perms::others_exec,
                    ec);
    CHECK_MSG(!ec, "fake tool must be executable: " + ec.message());
}

// Fabricate a tool that exits with `code`, ignoring its arguments.
static void fake_tool(const std::string& name, int code = 0) {
    write_exec(g_stub_bin + "/" + name,
               "#!/bin/sh\nexit " + std::to_string(code) + "\n");
}

// Fabricate pkg-config: exits 0 only for the modules listed in PKG_HAVE
// (space-separated, supplied by the test via setenv).
static void fake_pkg_config() {
    write_exec(g_stub_bin + "/pkg-config",
               "#!/bin/sh\n"
               "for arg in \"$@\"; do\n"
               "  case \"$arg\" in -*) continue ;; esac\n"
               "  case \" $PKG_HAVE \" in *\" $arg \"*) exit 0 ;; esac\n"
               "done\n"
               "exit 1\n");
}

// Fabricate aclocal: --print-ac-dir echoes a dir the test controls, so the
// AclocalMacro probe can find (or fail to find) its macro file there.
static void fake_aclocal(const std::string& macdir) {
    write_exec(g_stub_bin + "/aclocal", "#!/bin/sh\necho '" + macdir + "'\n");
}

// Point the process at ONLY the fabricated tools. The prober's /bin/sh inherits
// this PATH; nothing real leaks in.
static void use_stub_path() { setenv("PATH", g_stub_bin.c_str(), 1); }

// ---------------------------------------------------------------------------
// CLI-under-test seam (same idiom as test_v3_install.cpp / test_v5_dogfood.cpp)
// ---------------------------------------------------------------------------
//
// The Makefile hands every suite ./build/vcpm as argv[1]; these tests drive the
// REAL binary through a hermetic PATH and a recording fake-vcpkg, so the preflight
// contract is observed end-to-end, not just at the pure-function layer.

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test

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
    const int status = pclose(p);
    const int code =
        (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    return {code, out};
}

// Write a plain text file (the vcpm.json fixture).
static void write_text(const std::string& path, const std::string& body) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << body;
}

// The recording fake-vcpkg: every invocation appends its argv to $SHIM_RECORD/argv;
// a --dry-run invocation emits a canned plan. The plan defaults to one holding
// vcpkg-make (the autotools trigger); a test that needs a different graph writes
// $SHIM_PLAN and the spy cats it — the plan content is test data, not code.
// Pure shell builtins (echo, case, cat), so it works under a hermetic PATH
// where no real tool exists.
static void make_vcpkg_spy(const std::string& dir) {
    write_exec(dir + "/vcpkg",
               R"SHIM(#!/bin/sh
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
echo "$@" >> "$rec/argv"
case " $* " in
  *" --dry-run "*)
    if [ -n "$SHIM_PLAN" ] && [ -f "$SHIM_PLAN" ]; then
      cat "$SHIM_PLAN"
    else
      echo "The following packages will be built and installed:"
      echo "  * vcpkg-make:x64-linux@1.0.0"
    fi
    ;;
esac
exit 0
)SHIM");
}

// Did the spy ever see a --dry-run invocation? The honest proof that preflight
// consulted the oracle (or, with --no-preflight, that it did not).
static bool spy_saw_dryrun(const std::string& rec) {
    std::ifstream in(rec + "/argv");
    if (!in) return false;
    std::string line;
    while (std::getline(in, line))
        if (line.find("--dry-run") != std::string::npos) return true;
    return false;
}

// ---------------------------------------------------------------------------
// 1. trigger resolution — the knowledge table, read off the resolved graph
// ---------------------------------------------------------------------------

static void test_vcpkg_make_triggers_autotools() {
    // The pthread-stubs chain (sdl3 → libx11 → libxcb → pthread-stubs →
    // vcpkg-make) is the exact pain that motivated V6. A plan holding
    // vcpkg-make MUST surface the autotools capability.
    auto caps = vcpm::hostdeps::resolve({"vcpkg-make"});
    CHECK_EQ(names_of(caps), (std::vector<std::string>{"autotools"}));
}

static void test_windowing_ports_trigger_x11_gl() {
    // Every windowing/GPU port in the table rides the x11-gl capability on
    // Linux. One port → one capability; all five share it.
    for (const char* port :
         {"sdl3", "sdl2", "glfw3", "freeglut", "qtbase"}) {
        auto caps = vcpm::hostdeps::resolve({port});
        CHECK_EQ(names_of(caps), (std::vector<std::string>{"x11-gl"}));
    }
}

static void test_openssl_triggers_perl_core() {
    auto caps = vcpm::hostdeps::resolve({"openssl"});
    CHECK_EQ(names_of(caps), (std::vector<std::string>{"perl-core"}));
}

static void test_python_codegen_ports_trigger_python_build() {
    auto caps = vcpm::hostdeps::resolve({"vcpkg-tool-meson"});
    CHECK_EQ(names_of(caps), (std::vector<std::string>{"python-build"}));
    // harfbuzz/glib/gstreamer are the same codegen family.
    auto caps2 = vcpm::hostdeps::resolve({"harfbuzz", "glib", "gstreamer"});
    CHECK_EQ(names_of(caps2), (std::vector<std::string>{"python-build"}));
}

static void test_grammar_ports_trigger_bison_flex() {
    auto caps = vcpm::hostdeps::resolve({"mesa", "doxygen", "graphviz",
                                         "postgresql"});
    CHECK_EQ(names_of(caps), (std::vector<std::string>{"bison-flex"}));
}

// ---------------------------------------------------------------------------
// 2. the zero-bloat law — pure CMake/header-only graphs trigger NOTHING
// ---------------------------------------------------------------------------

static void test_header_only_graph_triggers_zero() {
    // fmt is the canonical header-only/CMake-only port: NO OS package check may
    // fire. This is the law that keeps Hello World users from seeing a 25-line
    // apt wall.
    CHECK_EQ(vcpm::hostdeps::resolve({"fmt"}).size(), 0u);
    CHECK_EQ(vcpm::hostdeps::resolve({}).size(), 0u);
    CHECK_EQ(vcpm::hostdeps::resolve({"not-a-real-port"}).size(), 0u);
}

// ---------------------------------------------------------------------------
// 3. one port, many capabilities — resolution is per-capability
// ---------------------------------------------------------------------------

static void test_angle_triggers_both_codegen_and_grammar() {
    // `angle` appears in BOTH the python-codegen family and the grammar family.
    // Resolution must surface both, never first-match-wins.
    auto caps = vcpm::hostdeps::resolve({"angle"});
    CHECK_EQ(names_of(caps),
             (std::vector<std::string>{"bison-flex", "python-build"}));
}

// ---------------------------------------------------------------------------
// 4. a combined plan unions its capabilities, deduplicated per capability
// ---------------------------------------------------------------------------

static void test_combined_plan_unions_capabilities() {
    auto caps = vcpm::hostdeps::resolve(
        {"vcpkg-make", "sdl3", "openssl", "vcpkg-tool-meson", "fmt"});
    CHECK_EQ(names_of(caps),
             (std::vector<std::string>{"autotools", "perl-core", "python-build",
                                       "x11-gl"}));
    // fmt contributed nothing; no capability appears twice.
    std::vector<std::string> names = names_of(caps);
    auto dup = std::adjacent_find(names.begin(), names.end());
    CHECK(dup == names.end());
}

// ---------------------------------------------------------------------------
// 5. host probing — the prober observes EXACTLY the stubbed host
// ---------------------------------------------------------------------------

static void test_probe_autotools_satisfied() {
    make_stub_root();
    // Every autotools tool present; aclocal doubles as the Command check AND
    // the --print-ac-dir oracle; the archive macro lives in its dir.
    for (const char* t : {"autoconf", "automake", "libtoolize", "m4", "make"})
        fake_tool(t);
    const std::string macdir = g_stub_root + "/mac";
    fs::create_directories(macdir);
    write_exec(macdir + "/ax_check_compile_flag.m4", "# dummy\n");
    fake_aclocal(macdir);
    use_stub_path();
    auto caps = vcpm::hostdeps::resolve({"vcpkg-make"});
    CHECK_EQ(caps.size(), 1u);
    std::vector<std::string> failing;
    CHECK(vcpm::hostdeps::probe_capability(caps[0], failing));
    CHECK_EQ(failing.size(), 0u);
}

static void test_probe_autotools_missing_fails_fast() {
    make_stub_root();
    // Everything EXCEPT autoconf. The prober must catch the one absence and
    // name it — this is the fail-fast-before-vcpkg-install law, in miniature.
    for (const char* t : {"automake", "libtoolize", "m4", "make"})
        fake_tool(t);
    const std::string macdir = g_stub_root + "/mac";
    fs::create_directories(macdir);
    write_exec(macdir + "/ax_check_compile_flag.m4", "# dummy\n");
    fake_aclocal(macdir); // aclocal present + echoes macdir → macro check passes
    use_stub_path();
    auto caps = vcpm::hostdeps::resolve({"vcpkg-make"});
    std::vector<std::string> failing;
    CHECK(!vcpm::hostdeps::probe_capability(caps[0], failing));
    CHECK_EQ(failing.size(), 1u); // only the autoconf-on-PATH fact fails
}

static void test_probe_x11_gl_via_pkg_config() {
    make_stub_root();
    fake_pkg_config();
    setenv("PKG_HAVE", "x11 gl", 1);
    use_stub_path();
    auto caps = vcpm::hostdeps::resolve({"sdl3"});
    std::vector<std::string> failing;
    CHECK(vcpm::hostdeps::probe_capability(caps[0], failing));
    // Drop gl: the probe must fail, naming the x11-gl capability's check.
    setenv("PKG_HAVE", "x11", 1);
    CHECK(!vcpm::hostdeps::probe_capability(caps[0], failing));
    CHECK_EQ(failing.size(), 1u);
}

static void test_probe_perl_core() {
    make_stub_root();
    fake_tool("perl"); // exit 0 → IPC::Cmd + FindBin "load"
    use_stub_path();
    auto caps = vcpm::hostdeps::resolve({"openssl"});
    std::vector<std::string> failing;
    CHECK(vcpm::hostdeps::probe_capability(caps[0], failing));
    CHECK_EQ(failing.size(), 0u);
}

static void test_probe_python_build() {
    make_stub_root();
    fake_tool("python3"); // exit 0 → setuptools + venv "import"
    use_stub_path();
    auto caps = vcpm::hostdeps::resolve({"vcpkg-tool-meson"});
    std::vector<std::string> failing;
    CHECK(vcpm::hostdeps::probe_capability(caps[0], failing));
}

static void test_probe_bison_flex_missing_fails() {
    make_stub_root();
    fake_tool("bison"); // flex pointedly absent
    use_stub_path();
    auto caps = vcpm::hostdeps::resolve({"mesa"});
    std::vector<std::string> failing;
    CHECK(!vcpm::hostdeps::probe_capability(caps[0], failing));
    CHECK_EQ(failing.size(), 1u);
}

// ---------------------------------------------------------------------------
// 6. plan discovery — vcpkg's dry-run text, parsed into bare port names
// ---------------------------------------------------------------------------
//
// The milestone hoped for `vcpkg install --dry-run --x-json`; probed 2026-12-13,
// vcpkg 2026-11-30 has NO --x-json (and depend-info rejects per-port args in
// manifest mode). The honest oracle is the human-readable dry-run plan on
// stdout: package lines carry a leading indent + optional "* " marker, then
// `name[features]:triplet@ver#portver`; prose headers start at column 0 with a
// capital. The parser reads bare names off that shape — total, never throws.

static void test_parse_plan_extracts_bare_names() {
    const std::string text =
        "Detecting compiler hash for triplet x64-linux...\n"
        "Compiler found: /usr/bin/c++\n"
        "The following packages are already installed:\n"
        "  * alsa:x64-linux@1.2.15.3#1\n"
        "  * bzip2[core,tool]:x64-linux@1.0.8#6\n"
        "    gtest:x64-linux@1.18.0\n"
        "The following packages will be built and installed:\n"
        "  * dav1d:x64-linux@1.5.5\n"
        "    libavif[core,dav1d]:x64-linux@1.4.2#1\n"
        "Additional packages (*) will be modified to complete this operation.\n";
    auto names = vcpm::hostdeps::parse_plan(text);
    std::sort(names.begin(), names.end());
    CHECK_EQ(names,
             (std::vector<std::string>{"alsa", "bzip2", "dav1d", "gtest",
                                       "libavif"}));
}

static void test_parse_plan_deduplicates() {
    const std::string text =
        "  * foo:x64-linux@1.0\n"
        "  * foo:x64-linux@1.0\n"
        "    bar:x64-linux@2.0\n";
    auto names = vcpm::hostdeps::parse_plan(text);
    std::sort(names.begin(), names.end());
    CHECK_EQ(names, (std::vector<std::string>{"bar", "foo"}));
}

static void test_parse_plan_prose_yields_nothing() {
    // Header/prose lines must NOT be mistaken for package lines: they start at
    // column 0 with a capital, and carry no `name:triplet` shape.
    CHECK_EQ(vcpm::hostdeps::parse_plan("").size(), 0u);
    CHECK_EQ(vcpm::hostdeps::parse_plan(
                 "The following packages are already installed:\n"
                 "Additional packages (*) will be modified.\n")
                 .size(),
             0u);
}

// ---------------------------------------------------------------------------
// 7. distro detection — which package manager manages this host?
// ---------------------------------------------------------------------------
//
// Detection probes PATH (the same `command -v` mechanism have_command uses), so
// the stubbed-PATH seam controls it exactly — no injection seam, no mocked
// internals. Native distro PMs outrank user-level ones: a box holding both apt
// and brew is managed by apt, and a hermetic PATH yields Unknown, never a guess.

static void test_detect_pacman_when_pacman_on_path() {
    make_stub_root();
    fake_tool("pacman");
    use_stub_path();
    CHECK_EQ(vcpm::hostdeps::detect_package_manager(),
             vcpm::hostdeps::PkgManager::Pacman);
}

static void test_detect_apt_when_apt_on_path() {
    make_stub_root();
    fake_tool("apt");
    use_stub_path();
    CHECK_EQ(vcpm::hostdeps::detect_package_manager(),
             vcpm::hostdeps::PkgManager::Apt);
}

static void test_detect_unknown_when_no_pm_present() {
    make_stub_root();
    // A hermetic PATH with no package manager at all: detection must report
    // Unknown rather than invent one.
    use_stub_path();
    CHECK_EQ(vcpm::hostdeps::detect_package_manager(),
             vcpm::hostdeps::PkgManager::Unknown);
}

static void test_detect_native_pm_outranks_brew() {
    make_stub_root();
    fake_tool("apt");
    fake_tool("brew");
    use_stub_path();
    // Both present: the native distro PM (apt) is what actually manages the
    // system, so it wins over the user-level brew.
    CHECK_EQ(vcpm::hostdeps::detect_package_manager(),
             vcpm::hostdeps::PkgManager::Apt);
}

static void test_detect_winget_when_only_winget_present() {
    make_stub_root();
    fake_tool("winget");
    use_stub_path();
    CHECK_EQ(vcpm::hostdeps::detect_package_manager(),
             vcpm::hostdeps::PkgManager::Winget);
}

static void test_suggest_for_returns_distro_fragment() {
    // The autotools capability knows apt/dnf/pacman/brew, but NOT winget —
    // POSIX build tools have no winget channel (Windows rides MSYS2). The
    // lookup is honest about that boundary: empty when the pairing is absent.
    auto caps = vcpm::hostdeps::resolve({"vcpkg-make"});
    CHECK_EQ(caps.size(), 1u);
    const auto& autotools = caps[0];
    CHECK_EQ(vcpm::hostdeps::suggest_for(vcpm::hostdeps::PkgManager::Pacman,
                                          autotools),
             (std::string("autoconf automake libtool autoconf-archive")));
    CHECK_EQ(vcpm::hostdeps::suggest_for(vcpm::hostdeps::PkgManager::Winget,
                                          autotools),
             (std::string("")));
}

// ---------------------------------------------------------------------------
// 8. R3 — the CLI surface: preflight fail-fast, --no-preflight, doctor
// ---------------------------------------------------------------------------
//
// The pure composition (preflight_from_plan) is observed through a hermetic PATH;
// the CLI wiring (fail-fast, --no-preflight, doctor) is observed by driving the
// real binary. No injection seam — the genuine code path, through a controlled
// host.

// preflight_from_plan composes parse → resolve → probe → split. Under a hermetic
// PATH the autotools tools are absent, so a vcpkg-make plan yields exactly one
// missing capability carrying the detected manager's one-liner — and nothing else.
static void test_preflight_from_plan_splits_verdict() {
    make_stub_root();
    use_stub_path(); // PATH = stub bin only: no autoconf/aclocal/libtoolize/...
    const std::string plan =
        "The following packages will be built and installed:\n"
        "  * vcpkg-make:x64-linux@1.0.0\n";
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman);
    CHECK_EQ(report.missing.size(), 1u);
    CHECK_EQ(report.missing[0].capability, std::string("autotools"));
    CHECK_EQ(report.missing[0].suggestion,
             std::string("autoconf automake libtool autoconf-archive"));
    CHECK_EQ(report.satisfied.size(), 0u);
}

static void test_pm_name_renders_every_manager() {
    CHECK_EQ(vcpm::hostdeps::pm_name(vcpm::hostdeps::PkgManager::Apt),
             std::string("apt"));
    CHECK_EQ(vcpm::hostdeps::pm_name(vcpm::hostdeps::PkgManager::Dnf),
             std::string("dnf"));
    CHECK_EQ(vcpm::hostdeps::pm_name(vcpm::hostdeps::PkgManager::Pacman),
             std::string("pacman"));
    CHECK_EQ(vcpm::hostdeps::pm_name(vcpm::hostdeps::PkgManager::Brew),
             std::string("brew"));
    CHECK_EQ(vcpm::hostdeps::pm_name(vcpm::hostdeps::PkgManager::Winget),
             std::string("winget"));
    CHECK_EQ(vcpm::hostdeps::pm_name(vcpm::hostdeps::PkgManager::Unknown),
             std::string("unknown"));
}

// `vcpm install` fail-fasts BEFORE vcpkg builds anything when the resolved graph
// demands a host prerequisite the host lacks. The spy proves the oracle was
// consulted; the report names the capability and the manager's one-liner.
static void test_cli_install_failfast_on_missing_capability() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    fake_tool("pacman"); // deterministic PM, so the suggestion is not host-bound
    use_stub_path();      // hermetic PATH: the autotools tools are absent
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"}})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " install");
    CHECK(r.code != 0); // preflight fail-fasted before vcpkg built anything
    CHECK_MSG(r.out.find("autotools") != std::string::npos,
              "the report names the missing capability");
    CHECK(spy_saw_dryrun(g_stub_root + "/rec")); // preflight consulted the oracle
}

// `--no-preflight` is the escape hatch: the dry-run oracle is never touched.
static void test_cli_install_no_preflight_skips_the_oracle() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    fake_tool("pacman");
    use_stub_path();
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"}})JSON");
    const auto r =
        run("cd " + root + " && " + g_vcpm + " install --no-preflight");
    (void)r;
    CHECK(!spy_saw_dryrun(g_stub_root + "/rec")); // the oracle was never touched
}

// `vcpm doctor` reports the verdict and exits nonzero when a prerequisite is
// missing — the CI gateable form of the same check install runs.
static void test_cli_doctor_reports_missing_prerequisite() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    fake_tool("pacman");
    use_stub_path();
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"}})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK(r.code != 0); // a prerequisite is missing
    CHECK_MSG(r.out.find("autotools") != std::string::npos,
              "doctor names the missing capability");
    CHECK_MSG(r.out.find("pacman") != std::string::npos,
              "doctor names the detected package manager");
}

// ---------------------------------------------------------------------------
// 9. R4 — systemDependencies: the schema law (camelCase, closed, total)
// ---------------------------------------------------------------------------
//
// Commander's rulings, 2026-12-13: string entries must name a knowledge-table
// capability (unknown dies at parse time, closed-schema style); object entries
// {name, <pm>: pkg} carry per-PM package names and are probed through the
// DETECTED manager; the field itself is camelCase — the multi-word-entry law.

// Join every diagnostic message — one string, one assertion surface.
static std::string errors_joined(const std::vector<vcpm::json::error>& errs) {
    std::string out;
    for (const auto& e : errs) {
        out += e.message;
        out += "\n";
    }
    return out;
}

// Render a packages map as "key=value,..." — sorted iteration makes it
// deterministic; the comparison is the contract, not the rendering.
static std::string packages_joined(
    const std::map<std::string, std::string>& m) {
    std::string out;
    for (const auto& kv : m) {
        if (!out.empty()) out += ",";
        out += kv.first + "=" + kv.second;
    }
    return out;
}

static vcpm::hostdeps::sysdep make_sysdep(const std::string& name) {
    vcpm::hostdeps::sysdep s;
    s.name = name;
    return s;
}

static vcpm::hostdeps::sysdep make_obj_sysdep(
    const std::string& name,
    const std::vector<std::pair<std::string, std::string>>& packages) {
    vcpm::hostdeps::sysdep s;
    s.name = name;
    for (const auto& kv : packages) s.packages[kv.first] = kv.second;
    return s;
}

static void test_schema_system_dependencies_accepts_both_shapes() {
    const std::string json = R"JSON({
      "name": "f",
      "systemDependencies": [
        "autotools",
        { "name": "udev", "pacman": "systemd-libs", "apt": "libudev-dev" }
      ]
    })JSON";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK_MSG(vr.ok, "both entry shapes must validate: " +
                         errors_joined(vr.errors));
    CHECK_EQ(vr.manifest.system_dependencies.size(), 2u);
    // Declaration order is preserved — the report order is the manifest order.
    CHECK_EQ(vr.manifest.system_dependencies[0].name, std::string("autotools"));
    CHECK_EQ(vr.manifest.system_dependencies[0].packages.size(), 0u);
    CHECK_EQ(vr.manifest.system_dependencies[1].name, std::string("udev"));
    CHECK_EQ(packages_joined(vr.manifest.system_dependencies[1].packages),
             std::string("apt=libudev-dev,pacman=systemd-libs"));
}

static void test_schema_system_dependencies_rejects_unknown_capability() {
    // String entries must name a knowledge-table capability: an unknown name
    // dies at parse time, not at build time with a ninja mystery.
    auto vr = vcpm::manifest::validate(
        R"JSON({"name":"f","systemDependencies":["not-a-capability"]})JSON",
        "vcpm.json");
    CHECK(!vr.ok);
    CHECK_MSG(errors_joined(vr.errors).find("not-a-capability") !=
                  std::string::npos,
              "the diagnostic must name the unknown capability");
    CHECK_MSG(errors_joined(vr.errors).find("autotools") != std::string::npos,
              "the diagnostic must teach the known capabilities");
}

static void test_schema_system_dependencies_rejects_bad_shapes() {
    // One table, every violation shape: the diagnostic must name the culprit.
    struct Case {
        const char* json;
        const char* must_mention;
    };
    const Case cases[] = {
        {R"JSON({"name":"f","systemDependencies":"autotools"})JSON",
         "must be an array"},
        {R"JSON({"name":"f","systemDependencies":[42]})JSON",
         "must be strings or objects"},
        {R"JSON({"name":"f","systemDependencies":[{"name":"udev","zypper":"libudev1"}]})JSON",
         "zypper"},
        {R"JSON({"name":"f","systemDependencies":[{"name":"udev","pacman":42}]})JSON",
         "string"},
        {R"JSON({"name":"f","systemDependencies":[{"name":"","pacman":"x"}]})JSON",
         "name"},
        {R"JSON({"name":"f","systemDependencies":[{"name":"udev","pacman":""}]})JSON",
         "non-empty"},
        {R"JSON({"name":"f","systemDependencies":[{"name":"udev"}]})JSON",
         "package-manager"},
    };
    for (const auto& c : cases) {
        auto vr = vcpm::manifest::validate(c.json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(errors_joined(vr.errors).find(c.must_mention) !=
                      std::string::npos,
                  std::string("diagnostic must mention \"") + c.must_mention +
                      "\", got: " + errors_joined(vr.errors));
    }
}

static void test_schema_system_dependencies_absent_or_empty() {
    // Absent is the common case; an empty array is a legal no-op — the same
    // tolerance the rest of the schema shows (empty deps, empty scripts).
    auto absent = vcpm::manifest::validate(R"JSON({"name":"f"})JSON",
                                           "vcpm.json");
    CHECK_MSG(absent.ok, "absent systemDependencies must validate: " +
                             errors_joined(absent.errors));
    CHECK_EQ(absent.manifest.system_dependencies.size(), 0u);
    auto empty = vcpm::manifest::validate(
        R"JSON({"name":"f","systemDependencies":[]})JSON", "vcpm.json");
    CHECK_MSG(empty.ok, "empty systemDependencies must validate: " +
                            errors_joined(empty.errors));
    CHECK_EQ(empty.manifest.system_dependencies.size(), 0u);
}

// ---------------------------------------------------------------------------
// 10. R4 — preflight composition: declared requirements ride the report
// ---------------------------------------------------------------------------
//
// preflight_from_plan grows a third input: the project's declared
// systemDependencies. Declared capabilities dedupe with graph-triggered ones;
// object entries are probed through the DETECTED manager's installed-query;
// entries whose PM key is absent on the host are silently skipped.

static void test_preflight_declared_capability_rides_the_report() {
    make_stub_root();
    use_stub_path(); // hermetic: no autotools tools → the capability is missing
    // A plan that triggers NOTHING (fmt is header-only) — yet the project
    // declares a capability the host lacks.
    const std::string plan =
        "The following packages will be built and installed:\n"
        "  * fmt:x64-linux@1.0\n";
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{make_sysdep("autotools")});
    CHECK_EQ(report.missing.size(), 1u);
    CHECK_EQ(report.missing[0].capability, std::string("autotools"));
    CHECK_EQ(report.missing[0].suggestion,
             std::string("autoconf automake libtool autoconf-archive"));
    CHECK_EQ(report.satisfied.size(), 0u);
}

static void test_preflight_declared_capability_dedupes_with_graph() {
    make_stub_root();
    use_stub_path();
    const std::string plan = "  * vcpkg-make:x64-linux@1.0.0\n";
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{make_sysdep("autotools")});
    // The graph already triggers autotools; the declaration must not double it.
    CHECK_EQ(report.missing.size(), 1u);
    CHECK_EQ(report.missing[0].capability, std::string("autotools"));
    CHECK_EQ(report.satisfied.size(), 0u);
}

static void test_preflight_object_form_probed_via_detected_pm() {
    make_stub_root();
    const std::string plan = "  * fmt:x64-linux@1.0\n";
    const auto s = make_obj_sysdep(
        "udev", {{"pacman", "systemd-libs"}, {"apt", "libudev-dev"}});
    // pacman says "installed" → satisfied.
    fake_tool("pacman");
    use_stub_path();
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{s});
    CHECK_EQ(report.satisfied, (std::vector<std::string>{"udev"}));
    CHECK_EQ(report.missing.size(), 0u);
    // pacman says "not installed" → missing, suggestion = the PM's package.
    fake_tool("pacman", 1);
    auto report2 = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{s});
    CHECK_EQ(report2.missing.size(), 1u);
    CHECK_EQ(report2.missing[0].capability, std::string("udev"));
    CHECK_EQ(report2.missing[0].suggestion, std::string("systemd-libs"));
    CHECK_EQ(report2.satisfied.size(), 0u);
}

static void test_preflight_object_form_skipped_when_key_absent() {
    make_stub_root();
    use_stub_path();
    const std::string plan = "  * fmt:x64-linux@1.0\n";
    // The entry maps apt only; the host is pacman → silently skipped, never
    // fabricated as missing (a pacman host has no libudev-dev to install).
    const auto s = make_obj_sysdep("udev", {{"apt", "libudev-dev"}});
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{s});
    CHECK_EQ(report.satisfied.size(), 0u);
    CHECK_EQ(report.missing.size(), 0u);
    // Unknown PM: nothing can be probed → skipped, never guessed.
    auto report2 = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Unknown,
        std::vector<vcpm::hostdeps::sysdep>{s});
    CHECK_EQ(report2.satisfied.size(), 0u);
    CHECK_EQ(report2.missing.size(), 0u);
}

static void test_preflight_object_form_selects_detected_pm_key() {
    make_stub_root();
    fake_tool("pacman", 1); // "not installed"
    use_stub_path();
    const std::string plan = "  * fmt:x64-linux@1.0\n";
    const auto s = make_obj_sysdep(
        "udev", {{"pacman", "systemd-libs"}, {"apt", "libudev-dev"},
                 {"dnf", "systemd-devel"}});
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{s});
    CHECK_EQ(report.missing.size(), 1u);
    // The suggestion is the PACMAN package — the detected manager's key wins,
    // never the apt or dnf one.
    CHECK_EQ(report.missing[0].capability, std::string("udev"));
    CHECK_EQ(report.missing[0].suggestion, std::string("systemd-libs"));
}

// ---------------------------------------------------------------------------
// 11. R4 — the CLI surface: doctor + install fail-fast over declared deps
// ---------------------------------------------------------------------------

static void test_cli_doctor_reports_declared_system_dependency() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    fake_tool("pacman", 1); // pacman says "not installed" → the dep is missing
    use_stub_path();
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"},
                       "systemDependencies": [
                         {"name": "udev", "pacman": "systemd-libs"}
                       ]})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK(r.code != 0);
    CHECK_MSG(r.out.find("udev") != std::string::npos,
              "doctor names the declared system dependency");
    CHECK_MSG(r.out.find("systemd-libs") != std::string::npos,
              "doctor names the manager's package");
    // The graph-triggered capability still rides along (spy's default plan).
    CHECK_MSG(r.out.find("autotools") != std::string::npos,
              "the graph-triggered capability still rides along");
}

static void test_cli_install_failfast_on_declared_capability_only() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    fake_tool("pacman");
    use_stub_path();
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    // A plan that triggers NOTHING — yet the project declares a capability the
    // host lacks. Preflight must still fail fast before vcpkg builds anything.
    write_text(g_stub_root + "/plan.txt",
               "The following packages will be built and installed:\n"
               "  * fmt:x64-linux@1.0\n");
    setenv("SHIM_PLAN", (g_stub_root + "/plan.txt").c_str(), 1);
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"},
                       "systemDependencies": ["autotools"]})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " install");
    CHECK(r.code != 0); // preflight fail-fasted before vcpkg built anything
    CHECK_MSG(r.out.find("autotools") != std::string::npos,
              "the report names the declared missing capability");
    CHECK(spy_saw_dryrun(g_stub_root + "/rec")); // the oracle was consulted
}

// ---------------------------------------------------------------------------
// 12. R5 — the probe cache: ~/.vcpm/host-caps.json, 0ms steady state
// ---------------------------------------------------------------------------
//
// MILESTONES V6: "cache passing probes in ~/.vcpm/host-caps.json (keyed by
// OS/distro version) for 0ms steady-state startup". The cache is a PERFORMANCE
// layer, never a correctness one: it stores only PASSING verdicts, dies with the
// OS key (a distro change re-probes everything), and every failure to read it
// is silent — a missing cache must never break a build.

static void test_cache_roundtrip() {
    make_stub_root();
    const std::string path = g_stub_root + "/host-caps.json";
    const vcpm::caps::caps_cache c{"cachyos rolling", {"autotools", "x11-gl"}};
    CHECK_MSG(vcpm::caps::cache_save(path, c), "cache_save must succeed");
    const auto loaded = vcpm::caps::cache_load(path);
    CHECK_EQ(loaded.os, std::string("cachyos rolling"));
    CHECK_EQ(loaded.satisfied, (std::vector<std::string>{"autotools", "x11-gl"}));
}

static void test_cache_is_total_on_missing_or_corrupt() {
    make_stub_root();
    // Missing file: empty cache, never an error, never a throw.
    const auto missing = vcpm::caps::cache_load(g_stub_root + "/nope.json");
    CHECK_EQ(missing.os, std::string(""));
    CHECK_EQ(missing.satisfied.size(), 0u);
    // Corrupt file: same honesty. The cache is best-effort by contract.
    const std::string junk = g_stub_root + "/junk.json";
    write_text(junk, "{not json at all <<<>>>");
    const auto corrupt = vcpm::caps::cache_load(junk);
    CHECK_EQ(corrupt.os, std::string(""));
    CHECK_EQ(corrupt.satisfied.size(), 0u);
    // Wrong shape (object, not array): empty, never a guess.
    const std::string wrong = g_stub_root + "/wrong.json";
    write_text(wrong, "{\"os\": \"x\", \"satisfied\": \"autotools\"}");
    const auto shaped = vcpm::caps::cache_load(wrong);
    CHECK_EQ(shaped.os, std::string(""));
    CHECK_EQ(shaped.satisfied.size(), 0u);
}

static void test_os_key_from_parses_os_release() {
    // The key is the distro's own words: ID + VERSION_ID, space-joined.
    CHECK_EQ(vcpm::caps::os_key_from("ID=cachyos\nVERSION_ID=rolling\n"),
             std::string("cachyos rolling"));
    CHECK_EQ(vcpm::caps::os_key_from("NAME=\"CachyOS\"\nID=fedora\n"
                                      "VERSION_ID=\"41\"\n"),
             std::string("fedora 41"));
    // No ID (or no file, modeled as empty text): the honest fallback.
    CHECK_EQ(vcpm::caps::os_key_from(""), std::string("unknown"));
    CHECK_EQ(vcpm::caps::os_key_from("NAME=whatever\n"), std::string("unknown"));
}

static void test_cache_path_resolution() {
    // VCPM_CACHE_HOME wins when set; else $HOME/.vcpm; else disabled ("").
    const char* home = getenv("VCPM_CACHE_HOME");
    char* saved_home = home ? strdup(home) : nullptr;
    setenv("VCPM_CACHE_HOME", "/tmp/opencode/caps-test-home", 1);
    CHECK_EQ(vcpm::caps::cache_path(),
             std::string("/tmp/opencode/caps-test-home/host-caps.json"));
    unsetenv("VCPM_CACHE_HOME");
    const char* saved_home_env = getenv("HOME");
    setenv("HOME", "/tmp/opencode/caps-test-user", 1);
    CHECK_EQ(vcpm::caps::cache_path(),
             std::string("/tmp/opencode/caps-test-user/.vcpm/host-caps.json"));
    // Restore the environment exactly as we found it (tests share a process).
    if (saved_home) setenv("VCPM_CACHE_HOME", saved_home, 1);
    else unsetenv("VCPM_CACHE_HOME");
    if (saved_home_env) setenv("HOME", saved_home_env, 1);
    else unsetenv("HOME");
    free(saved_home);
}

static void test_preflight_seeded_capability_skips_probe() {
    make_stub_root();
    use_stub_path(); // hermetic: autotools tools absent → probing WOULD fail
    // The graph triggers autotools (vcpkg-make in the plan).
    const std::string plan = "  * vcpkg-make:x64-linux@1.0.0\n";
    // Seeded says "autotools passed before" → satisfied WITHOUT probing, even
    // though the hermetic PATH would fail the genuine check. The cache suppresses
    // probes; it never fabricates.
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Unknown,
        std::vector<vcpm::hostdeps::sysdep>{},
        std::vector<std::string>{"autotools"});
    CHECK_EQ(report.satisfied, (std::vector<std::string>{"autotools"}));
    CHECK_EQ(report.missing.size(), 0u);
    // Seeded with an UNRELATED name: nothing is suppressed — autotools is
    // probed honestly and fails against the hermetic PATH.
    auto report2 = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Unknown,
        std::vector<vcpm::hostdeps::sysdep>{},
        std::vector<std::string>{"not-in-this-graph"});
    CHECK_EQ(report2.satisfied.size(), 0u);
    CHECK_EQ(report2.missing.size(), 1u);
    CHECK_EQ(report2.missing[0].capability, std::string("autotools"));
}

static void test_preflight_seeded_object_entry_skips_probe() {
    make_stub_root();
    fake_tool("pacman", 1); // pacman would say "not installed" → missing
    use_stub_path();
    const std::string plan = "  * fmt:x64-linux@1.0\n";
    const auto s = make_obj_sysdep("udev", {{"pacman", "systemd-libs"}});
    // Unseeded: the probe runs, verdict is missing.
    auto report = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{s});
    CHECK_EQ(report.missing.size(), 1u);
    // Seeded: the probe is suppressed, the cached PASS stands.
    auto report2 = vcpm::hostdeps::preflight_from_plan(
        plan, vcpm::hostdeps::PkgManager::Pacman,
        std::vector<vcpm::hostdeps::sysdep>{s},
        std::vector<std::string>{"udev"});
    CHECK_EQ(report2.satisfied, (std::vector<std::string>{"udev"}));
    CHECK_EQ(report2.missing.size(), 0u);
}

static void test_cli_cache_serves_steady_state() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    const std::string cache_dir = g_stub_root + "/cache";
    setenv("VCPM_CACHE_HOME", cache_dir.c_str(), 1);
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    fake_pkg_config();
    setenv("PKG_HAVE", "x11 gl", 1);
    use_stub_path();
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"},
                       "systemDependencies": ["x11-gl"]})JSON");
    // Run 1: the x11-gl probe GENUINELY passes (fake pkg-config knows x11+gl);
    // autotools is missing (graph-triggered by the spy's plan, hermetic PATH).
    const auto r1 = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK(r1.code != 0); // autotools missing keeps doctor honest
    CHECK_MSG(r1.out.find("x11-gl") != std::string::npos,
              "run 1 reports x11-gl (genuinely probed)");
    CHECK(fs::exists(cache_dir + "/host-caps.json")); // the PASS was cached
    // Run 2: the fake pkg-config is DESTROYED. If anything re-probed, x11-gl
    // would now be missing. The cache serves it — 0ms steady state.
    fs::remove(g_stub_bin + "/pkg-config");
    const auto r2 = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK(r2.code != 0); // still honest about autotools
    CHECK_MSG(r2.out.find("x11-gl") != std::string::npos,
              "run 2 still reports x11-gl satisfied — served from cache, "
              "not re-probed");
    CHECK_MSG(r2.out.find("autotools") != std::string::npos,
              "the genuinely-missing capability is never cached as satisfied");
}

static void test_cli_cache_os_mismatch_is_discarded() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    const std::string cache_dir = g_stub_root + "/cache";
    setenv("VCPM_CACHE_HOME", cache_dir.c_str(), 1);
    setenv("SHIM_RECORD", (g_stub_root + "/rec").c_str(), 1);
    fs::create_directories(g_stub_root + "/rec");
    fake_pkg_config();
    setenv("PKG_HAVE", "x11 gl", 1);
    use_stub_path();
    // A cache from ANOTHER distro version: must not seed anything.
    write_text(cache_dir + "/host-caps.json",
               "{\"os\": \"bogus-distro 99\", \"satisfied\": [\"autotools\"]}");
    const std::string root = g_stub_root + "/proj";
    write_text(root + "/vcpm.json",
               R"JSON({"name": "f", "deps": {"fakelib": "*"},
                       "systemDependencies": ["x11-gl"]})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK(r.code != 0); // autotools missing (the bogus cache entry was discarded)
    CHECK_MSG(r.out.find("autotools") != std::string::npos,
              "the mismatched cache seeded nothing — autotools is probed fresh");
    // The run re-keys the cache to THIS host's os key: honest books.
    const auto rekeyed = vcpm::caps::cache_load(cache_dir + "/host-caps.json");
    CHECK_MSG(rekeyed.os == vcpm::caps::os_key(),
              "the cache is re-keyed to the current OS after a mismatch");
    CHECK_MSG(rekeyed.os != "bogus-distro 99",
              "the bogus key is gone, replaced by reality");
}

int main(int argc, char** argv) {
    // The Makefile hands us ./build/vcpm; the CLI tests cd into a temp project
    // before invoking it, so pin it to an absolute path (the test_v4 idiom) or
    // the relative path resolves against the temp dir and vanishes.
    if (argc >= 2) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_vcpkg_make_triggers_autotools();
    test_windowing_ports_trigger_x11_gl();
    test_openssl_triggers_perl_core();
    test_python_codegen_ports_trigger_python_build();
    test_grammar_ports_trigger_bison_flex();
    test_header_only_graph_triggers_zero();
    test_angle_triggers_both_codegen_and_grammar();
    test_combined_plan_unions_capabilities();
    test_probe_autotools_satisfied();
    test_probe_autotools_missing_fails_fast();
    test_probe_x11_gl_via_pkg_config();
    test_probe_perl_core();
    test_probe_python_build();
    test_probe_bison_flex_missing_fails();
    test_parse_plan_extracts_bare_names();
    test_parse_plan_deduplicates();
    test_parse_plan_prose_yields_nothing();
    test_detect_pacman_when_pacman_on_path();
    test_detect_apt_when_apt_on_path();
    test_detect_unknown_when_no_pm_present();
    test_detect_native_pm_outranks_brew();
    test_detect_winget_when_only_winget_present();
    test_suggest_for_returns_distro_fragment();
    test_preflight_from_plan_splits_verdict();
    test_pm_name_renders_every_manager();
    test_cli_install_failfast_on_missing_capability();
    test_cli_install_no_preflight_skips_the_oracle();
    test_cli_doctor_reports_missing_prerequisite();
    test_schema_system_dependencies_accepts_both_shapes();
    test_schema_system_dependencies_rejects_unknown_capability();
    test_schema_system_dependencies_rejects_bad_shapes();
    test_schema_system_dependencies_absent_or_empty();
    test_preflight_declared_capability_rides_the_report();
    test_preflight_declared_capability_dedupes_with_graph();
    test_preflight_object_form_probed_via_detected_pm();
    test_preflight_object_form_skipped_when_key_absent();
    test_preflight_object_form_selects_detected_pm_key();
    test_cli_doctor_reports_declared_system_dependency();
    test_cli_install_failfast_on_declared_capability_only();
    test_cache_roundtrip();
    test_cache_is_total_on_missing_or_corrupt();
    test_os_key_from_parses_os_release();
    test_cache_path_resolution();
    test_preflight_seeded_capability_skips_probe();
    test_preflight_seeded_object_entry_skips_probe();
    test_cli_cache_serves_steady_state();
    test_cli_cache_os_mismatch_is_discarded();
    return harness::summary("test_v6_sysdeps");
}