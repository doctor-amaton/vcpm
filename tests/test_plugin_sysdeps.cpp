// tests/test_plugin_sysdeps.cpp — the V8-R3 contract: plugin system_dependencies
// compose into V6 preflight.
//
// The laws pinned here:
//
//   1. DOCTOR INTEGRATION — a plugin response's system_dependencies join the
//      preflight composition: `vcpm doctor` reports them (missing → exit 1
//      naming the capability; satisfied → the satisfied line), because a
//      plugin-declared prerequisite IS a host prerequisite.
//   2. THE COMPOSITION ORDER — graph-triggered capabilities lead, then
//      manifest-declared systemDependencies, then plugin-declared ones (in
//      plugin invocation order: target-name sorted). First source wins the
//      dedupe: a capability appears exactly once, wherever it came from.
//   3. INSTALL FAIL-FAST — the same composition gates `vcpm install`: a
//      missing plugin sysdep aborts BEFORE vcpkg builds anything; --no-preflight
//      bypasses the whole gate.
//   4. THE BINDING LAW EXTENDS — a declared-but-unbound plugin is never
//      invoked (no target uses its type), so it contributes no sysdeps.
//   5. TOTALITY — an unknown capability in a plugin response dies through the
//      doctor path exactly as it dies through the build path (validate_response
//      is the single gate).
//   6. THE PROBE CACHE APPLIES — plugin sysdeps ride the R5 cache: a seeded
//      PASSING verdict suppresses the probe, even when the underlying tools
//      vanish from PATH.
//   7. BUILD NEVER GATES — plugin sysdeps compose into preflight (install /
//      doctor) ONLY. `vcpm build` has no preflight (V6 law): a missing plugin
//      sysdep never blocks a build.
//
// The prober is observed through a hermetic PATH (the V6 law): fabricate the
// tools a capability demands — or pointedly omit them — and the verdict follows.

#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// ---------------------------------------------------------------------------
// globals & helpers (the V6/V8 idiom: harness macros, popen capture, mkdtemp)
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                  // per-run fixture dir
static std::string g_stub_bin;              // fabricated tool home

// Per-test hermetic root. The hermeticity law: shim env is CLEARED here, never
// leaked BETWEEN tests; the probe cache gets a hermetic home (never ~/.vcpm).
static void make_stub_root() {
    char tmpl[] = "/tmp/vcpm-v8r3-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    g_tmp = d ? std::string(d) : std::string();
    g_stub_bin = g_tmp + "/bin";
    fs::create_directories(g_stub_bin);
    setenv("VCPM_CACHE_HOME", (g_tmp + "/cache").c_str(), 1);
    unsetenv("SHIM_PLAN");
    unsetenv("SHIM_RECORD");
    unsetenv("PKG_HAVE");
    unsetenv("ACLOCAL_PATH");
}

// Point the process at ONLY the fabricated tools: the prober's /bin/sh inherits
// this PATH; nothing real leaks in.
static void use_stub_path() { setenv("PATH", g_stub_bin.c_str(), 1); }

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

static void write_text(const std::string& path, const std::string& body) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << body;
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

// Make the bison-flex capability SATISFIED: fake bison + flex on PATH.
static void satisfy_bison_flex() {
    fake_tool("bison");
    fake_tool("flex");
}

// Make the autotools capability SATISFIED: all six Command-check tools plus an
// aclocal macro dir holding ax_check_compile_flag.m4 (both checks).
static void satisfy_autotools() {
    for (const char* t : {"autoconf", "automake", "aclocal", "libtoolize",
                          "m4", "make"})
        fake_tool(t);
    fake_aclocal(g_tmp + "/macdir");
    write_text(g_tmp + "/macdir/ax_check_compile_flag.m4", "# evidence\n");
}

// Make the x11-gl capability SATISFIED: pkg-config knows x11 + gl.
static void satisfy_x11_gl() {
    fake_pkg_config();
    setenv("PKG_HAVE", "x11 gl", 1);
}

// The recording fake-vcpkg (the V6 idiom): every invocation appends its argv to
// $SHIM_RECORD/argv; a --dry-run invocation emits $SHIM_PLAN (or the default
// vcpkg-make plan). PURE SHELL BUILTINS ONLY (echo, case, read, printf): under
// the hermetic PATH there is no external cat/mkdir, so the fixture creates
// nothing — tests that need the triplet dir pre-create it from C++ (what real
// vcpkg fabricates, the fixture fabricates honestly).
static void make_vcpkg_spy(const std::string& dir) {
    write_exec(dir + "/vcpkg",
               R"SHIM(#!/bin/sh
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
echo "$@" >> "$rec/argv"
case " $* " in
  *" --dry-run "*)
    if [ -n "$SHIM_PLAN" ] && [ -f "$SHIM_PLAN" ]; then
      while IFS= read -r line; do printf '%s\n' "$line"; done < "$SHIM_PLAN"
    else
      echo "The following packages will be built and installed:"
      echo "  * vcpkg-make:x64-linux@1.0.0"
    fi
    ;;
esac
exit 0
)SHIM");
}

static void record_dir() {
    setenv("SHIM_RECORD", (g_tmp + "/rec").c_str(), 1);
    fs::create_directories(g_tmp + "/rec");
}

// Did the spy ever see a --dry-run invocation?
static bool spy_saw_dryrun() {
    std::ifstream in(g_tmp + "/rec/argv");
    if (!in) return false;
    std::string line;
    while (std::getline(in, line))
        if (line.find("--dry-run") != std::string::npos) return true;
    return false;
}

// Did the spy ever see a REAL install (an argv line that is not a dry-run)?
static bool spy_saw_real_install() {
    std::ifstream in(g_tmp + "/rec/argv");
    if (!in) return false;
    std::string line;
    while (std::getline(in, line))
        if (line.find("--dry-run") == std::string::npos) return true;
    return false;
}

// A script plugin answering with a canned response (the R1 idiom, hermetic
// edition): it drains its stdin payload with the `read` BUILTIN (cat is external
// — the hermetic PATH has none — and an undrained stdin pipe can deadlock
// against the parent's write), then prints the response with `printf` (also a
// builtin). When a sink path is given, the plugin CREATES it: the file's
// existence is the witness that the plugin was invoked (the binding law).
static void make_sysdep_plugin(const std::string& name,
                               const std::vector<std::string>& sysdeps,
                               const std::string& sink = "") {
    json resp = json::object();
    resp["api_version"] = 1;
    resp["rules"] = json::array();
    resp["edges"] = json::array();
    resp["exported_outputs"] = json::array();
    resp["required_tools"] = json::array();
    auto sd = json::array();
    for (const auto& s : sysdeps) sd.push_back(s);
    resp["system_dependencies"] = std::move(sd);
    std::string s = "#!/bin/sh\n";
    if (!sink.empty()) s += ": > \"" + sink + "\"\n"; // witness: file exists
    s += "while read -r line; do :; done\n";          // drain stdin (builtin)
    s += "printf '%s\\n' '" + resp.dump() + "'\n";
    write_exec(g_stub_bin + "/vcpm-plugin-" + name, s);
}

// A minimal manifest: name + declared plugins + plugin-type targets whose config
// is irrelevant to the script plugins (they answer from a heredoc).
static std::string make_manifest(const std::vector<std::string>& plugins,
                                 const std::vector<std::pair<std::string, std::string>>& targets) {
    json m = json::object();
    m["name"] = "f";
    auto pl = json::array();
    for (const auto& p : plugins) pl.push_back(p);
    m["plugins"] = std::move(pl);
    auto tg = json::object();
    for (const auto& [tname, ttype] : targets) {
        tg[tname] = json::object();
        tg[tname]["type"] = ttype;
        tg[tname]["config"] = "ignored-by-script-plugins";
    }
    m["targets"] = std::move(tg);
    return m.dump();
}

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

static size_t count_occurrences(const std::string& hay,
                                const std::string& needle) {
    size_t count = 0, pos = hay.find(needle);
    while (pos != std::string::npos) {
        ++count;
        pos = hay.find(needle, pos + needle.size());
    }
    return count;
}

// ---------------------------------------------------------------------------
// 1. doctor integration — plugin sysdeps join the preflight report
// ---------------------------------------------------------------------------

static void test_doctor_reports_missing_plugin_sysdep() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path(); // hermetic: bison/flex absent → bison-flex MISSING
    // Empty plan: no graph capabilities — the ONLY missing prerequisite is the
    // plugin-declared one, so the exit code pins THAT law, not a default plan.
    write_text(g_tmp + "/plan", "");
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    make_sysdep_plugin("sysdep1", {"bison-flex"});
    const std::string root = g_tmp + "/proj";
    write_text(root + "/vcpm.json", make_manifest({"sysdep1"},
                                                   {{"s", "sysdep1"}}));
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code != 0, "doctor exits nonzero when a plugin sysdep is missing");
    CHECK_MSG(r.out.find("bison-flex") != std::string::npos,
              "the report names the plugin-declared capability");
}

static void test_doctor_reports_satisfied_plugin_sysdep() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    write_text(g_tmp + "/plan", ""); // no graph capabilities: plugin channel only
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    satisfy_bison_flex(); // the host fact holds → satisfied
    make_sysdep_plugin("sysdep1", {"bison-flex"});
    const std::string root = g_tmp + "/proj";
    write_text(root + "/vcpm.json", make_manifest({"sysdep1"},
                                                   {{"s", "sysdep1"}}));
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor exits zero when every prerequisite holds");
    CHECK_MSG(r.out.find("satisfied: bison-flex") != std::string::npos,
              "the satisfied line carries the plugin-declared capability: " + r.out);
}

// ---------------------------------------------------------------------------
// 2. the composition order — graph leads, manifest declared, plugin declared
// ---------------------------------------------------------------------------

static void test_composition_order_graph_manifest_plugin() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    // The graph trigger: a plan holding `mesa` demands bison-flex.
    write_text(g_tmp + "/plan", "  * mesa:x64-linux@1.0.0\n");
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    // All three capabilities made satisfied, so the ORDER is observable.
    satisfy_bison_flex();
    satisfy_autotools();
    satisfy_x11_gl();
    make_sysdep_plugin("sysdep1", {"x11-gl"});
    const std::string root = g_tmp + "/proj";
    // The manifest declares autotools (the MIDDLE source of the order law).
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"sysdep1\"], "
               "\"systemDependencies\": [\"autotools\"], \"targets\": {"
               "\"s\": {\"type\": \"sysdep1\"}}}");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "every prerequisite holds");
    CHECK_MSG(r.out.find("satisfied: bison-flex, autotools, x11-gl") !=
                  std::string::npos,
              "graph-triggered leads, manifest-declared follows, plugin-declared "
              "trails: " + r.out);
}

static void test_plugin_sysdep_dedupes_with_manifest_declaration() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    write_text(g_tmp + "/plan", ""); // no graph capabilities
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    satisfy_bison_flex();
    make_sysdep_plugin("sysdep1", {"bison-flex"});
    const std::string root = g_tmp + "/proj";
    // The manifest declares the SAME capability: it must appear exactly once.
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"sysdep1\"], "
               "\"systemDependencies\": [\"bison-flex\"], \"targets\": {"
               "\"s\": {\"type\": \"sysdep1\"}}}");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "all satisfied");
    CHECK_MSG(count_occurrences(r.out, "bison-flex") == 1,
              "a capability appears exactly once, wherever it came from: " + r.out);
}

static void test_two_plugins_contribute_in_target_order() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    write_text(g_tmp + "/plan", "");
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    satisfy_bison_flex();
    satisfy_x11_gl();
    make_sysdep_plugin("one", {"bison-flex"});
    make_sysdep_plugin("two", {"x11-gl"});
    const std::string root = g_tmp + "/proj";
    // Targets a (type one) and b (type two): invocation is target-name sorted,
    // so plugin one's sysdeps compose before plugin two's.
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"one\", \"two\"], \"targets\": "
               "{\"a\": {\"type\": \"one\"}, \"b\": {\"type\": \"two\"}}}");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "all satisfied");
    CHECK_MSG(r.out.find("satisfied: bison-flex, x11-gl") !=
                  std::string::npos,
              "plugin sysdeps compose in target-name order: " + r.out);
}

// ---------------------------------------------------------------------------
// 3. install fail-fast — the same composition gates the install channel
// ---------------------------------------------------------------------------

static void test_install_failfasts_on_plugin_sysdep() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    // Empty plan: the ONLY missing prerequisite is the plugin-declared one.
    write_text(g_tmp + "/plan", "");
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    make_sysdep_plugin("sysdep1", {"bison-flex"}); // bison/flex absent: MISSING
    const std::string root = g_tmp + "/proj";
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"sysdep1\"], \"deps\": "
               "{\"fakelib\": \"*\"}, \"targets\": {\"s\": "
               "{\"type\": \"sysdep1\"}}}");
    const auto r = run("cd " + root + " && " + g_vcpm + " install");
    CHECK_MSG(r.code != 0, "install fail-fasts BEFORE vcpkg builds anything");
    CHECK_MSG(r.out.find("bison-flex") != std::string::npos,
              "the report names the plugin-declared capability");
    CHECK(spy_saw_dryrun());           // preflight consulted the oracle
    CHECK_MSG(!spy_saw_real_install(), // the real install NEVER ran
              "vcpm install aborted before invoking vcpkg install: " + r.out);
}

static void test_install_no_preflight_bypasses_the_gate() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    make_sysdep_plugin("sysdep1", {"bison-flex"});
    const std::string root = g_tmp + "/proj";
    // The real vcpkg fabricates vcpkg_installed/<triplet>/{include,lib}/...;
    // the fixture fabricates it honestly (the spy is builtin-only, and the
    // hermetic PATH has no mkdir). scan_triplets counts a triplet by the
    // STRUCTURAL PREFIX rule: a dir with an include/ or lib/ inside.
    fs::create_directories(root + "/.dependencies/vcpkg_installed/x64-linux/include");
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"sysdep1\"], \"deps\": "
               "{\"fakelib\": \"*\"}, \"targets\": {\"s\": "
               "{\"type\": \"sysdep1\"}}}");
    const auto r =
        run("cd " + root + " && " + g_vcpm + " install --no-preflight");
    CHECK_MSG(!spy_saw_dryrun(), "the oracle was never touched");
    CHECK_MSG(spy_saw_real_install(), "the install proceeded anyway");
    CHECK_MSG(r.code == 0, "--no-preflight is a complete escape: " + r.out);
}

// ---------------------------------------------------------------------------
// 4. the binding law extends — unbound plugins are never invoked
// ---------------------------------------------------------------------------

static void test_unbound_plugin_contributes_nothing() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    write_text(g_tmp + "/plan", "");
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    satisfy_bison_flex();
    make_sysdep_plugin("ghost", {"bison-flex"}, g_tmp + "/plugin_calls.log");
    const std::string root = g_tmp + "/proj";
    // The plugin is DECLARED but no target binds to its type: it must never be
    // invoked, so it must contribute no sysdeps. The witness: the plugin's own
    // invocation log stays absent.
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"ghost\"], \"targets\": {}}");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "an unbound plugin cannot fail the doctor");
    CHECK_MSG(!fs::exists(g_tmp + "/plugin_calls.log"),
              "an unbound plugin is never invoked");
    // The control: bind a target and the SAME plugin fires (the log appears).
    write_text(root + "/vcpm.json",
               "{\"name\": \"f\", \"plugins\": [\"ghost\"], \"targets\": "
               "{\"s\": {\"type\": \"ghost\"}}}");
    const auto r2 = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK(r2.code == 0);
    CHECK_MSG(fs::exists(g_tmp + "/plugin_calls.log"),
              "a bound plugin IS invoked — the asymmetry is the semantics");
}

// ---------------------------------------------------------------------------
// 5. totality — an unknown capability dies through the doctor path too
// ---------------------------------------------------------------------------

static void test_doctor_dies_on_unknown_plugin_sysdep() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    write_text(g_tmp + "/plan", ""); // the plugin error is the ONLY verdict
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    make_sysdep_plugin("sysdep1", {"nonsense-capability"});
    const std::string root = g_tmp + "/proj";
    write_text(root + "/vcpm.json", make_manifest({"sysdep1"},
                                                   {{"s", "sysdep1"}}));
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(r.code != 0, "an unknown capability dies through the doctor path");
    CHECK_MSG(r.out.find("nonsense-capability") != std::string::npos,
              "the diagnostic names the unknown capability");
}

// ---------------------------------------------------------------------------
// 6. the probe cache applies — a seeded verdict suppresses the probe
// ---------------------------------------------------------------------------

static void test_probe_cache_covers_plugin_sysdeps() {
    make_stub_root();
    make_vcpkg_spy(g_stub_bin);
    record_dir();
    use_stub_path();
    write_text(g_tmp + "/plan", ""); // no graph capabilities
    setenv("SHIM_PLAN", (g_tmp + "/plan").c_str(), 1);
    satisfy_bison_flex(); // the cold run's host fact holds
    make_sysdep_plugin("sysdep1", {"bison-flex"});
    const std::string root = g_tmp + "/proj";
    write_text(root + "/vcpm.json", make_manifest({"sysdep1"},
                                                   {{"s", "sysdep1"}}));
    const auto cold = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(cold.code == 0, "cold run: satisfied");
    CHECK_MSG(cold.out.find("satisfied: bison-flex") != std::string::npos,
              "the cold run reports the capability: " + cold.out);
    // The R5 law through the new path: the passing verdict is cached, and a
    // seeded name SUPPRESSES its probe — even when the tools vanish from PATH.
    fs::remove(g_stub_bin + "/bison");
    fs::remove(g_stub_bin + "/flex");
    const auto warm = run("cd " + root + " && " + g_vcpm + " doctor");
    CHECK_MSG(warm.code == 0,
              "the warm run stands on the cached verdict, not on PATH");
    CHECK_MSG(warm.out.find("satisfied: bison-flex") != std::string::npos,
              "the seeded capability suppresses its probe: " + warm.out);
}

// ---------------------------------------------------------------------------
// 7. build never gates — plugin sysdeps compose into preflight ONLY
// ---------------------------------------------------------------------------

static void test_plugin_sysdeps_never_gate_build() {
    make_stub_root();
    record_dir();
    use_stub_path();
    fake_tool("g++"); // the toolchain probe's demand; nothing ever compiles
    fake_tool("ninja"); // the build runner's demand; nothing ever builds
    fake_tool("ar");
    make_sysdep_plugin("sysdep1", {"bison-flex"}); // bison/flex ABSENT
    const std::string root = g_tmp + "/proj";
    write_text(root + "/vcpm.json", make_manifest({"sysdep1"},
                                                   {{"s", "sysdep1"}}));
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0,
              "plugin sysdeps never gate `vcpm build` (V6 law): " + r.out);
}

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    make_stub_root(); // sets g_tmp (the harness macro layer needs it first)

    test_doctor_reports_missing_plugin_sysdep();
    test_doctor_reports_satisfied_plugin_sysdep();
    test_composition_order_graph_manifest_plugin();
    test_plugin_sysdep_dedupes_with_manifest_declaration();
    test_two_plugins_contribute_in_target_order();
    test_install_failfasts_on_plugin_sysdep();
    test_install_no_preflight_bypasses_the_gate();
    test_unbound_plugin_contributes_nothing();
    test_doctor_dies_on_unknown_plugin_sysdep();
    test_probe_cache_covers_plugin_sysdeps();
    test_plugin_sysdeps_never_gate_build();

    return harness::summary("test_plugin_sysdeps");
}