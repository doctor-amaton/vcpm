// tests/test_channel_policy.cpp — V2.3: THE CHANNEL POLICY.
//
// The laws pinned here:
//
//   1. --use-vcpkg IS THE CI/DOCKER ESCAPE HATCH — it forces the vcpkg
//      channel for EVERY string-spec dep (the system-first filter is
//      bypassed: a host-resolvable dep STILL rides vcpkg), with ZERO
//      prompts. It is mutually exclusive with --system-deps (the pairing
//      law: the death names both).
//   2. THE RESOLUTION SECTION — .vcpmrc holds a reserved "resolution"
//      section: {"default": "<policy>", "deps": {"<dep>": "<policy>"}}.
//      The closed domain is "ask" | "vcpkg" | "system". An unknown value
//      dies naming it AND the domain; a non-object section, an unknown
//      member, or a non-object "deps" each die naming the offender. The
//      per-dep entry WINS over the global default; an absent section is
//      the system-first default (V2.2 behavior), never an error.
//   3. THE CHANNEL DECISION — per dep: --use-vcpkg > per-dep policy >
//      global default > system-first default. "vcpkg" rides vcpkg;
//      "system" rides the host (and DIES naming the dep when the host
//      cannot resolve it — the policy is explicit, the reality is not);
//      absent rides system-first. ONE decision function, every consumer.
//   4. THE ASK FLOWS — "ask" prompts ONLY on a TTY with CI unset and a
//      prompt accessor; the answer decides (s/system | v/vcpkg), a
//      decline/EOF/invalid falls back per config (the global default, else
//      system-first). A non-interactive run NEVER hangs: non-TTY, CI set,
//      or no prompt accessor -> the fallback stands, never a block.
//   5. THE RESOLUTION SECTION IS NOT A CONFIG ENTRY — the config loader
//      (env > .vcpmrc > default > prompt) skips the reserved "resolution"
//      key; a declared config entry still resolves beside it. The V24
//      flat-string contract holds (only "resolution" is exempted).
//
// The shim vcpkg is the normalization oracle (it records the generated
// vcpkg.json); the fake host .pc is steered by PKG_CONFIG_PATH (the
// 0.15.62 hermetic idiom). The decision logic is pinned IN-PROCESS with an
// injected prompt (the V24 no-sneakiness idiom); the CLI wiring is pinned
// by running the binary.

#include "vcpm/channel_policy.hpp"
#include "vcpm/config.hpp"
#include "vcpm/hostdeps.hpp"
#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house idiom)
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                 // per-run fixture dir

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

// THE NEVER-HANGS SAFEGUARD's timer, PROBED — never assumed. GNU
// coreutils' `timeout` rides Linux; brew coreutils' `gtimeout` rides
// macOS — Apple ships NEITHER under the bare name, so a macOS runner has
// no `timeout` at all and an inline wrapper dies "command not found".
// Absent both, the wrapper rides nothing: the law under test is "ask on a
// non-TTY never blocks," and the fallback completion (code == 0) is the
// real proof — the code is deterministic, proven not to block on the hosts
// that DO ride a timer. The host-honesty law: measure the host's own
// words, never its folklore.
static std::string timeout_guard() {
    if (run("command -v timeout").code == 0) return "timeout 30 ";
    if (run("command -v gtimeout").code == 0) return "gtimeout 30 ";
    return "";
}

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-chanpol-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

// ---------------------------------------------------------------------------
// the fake-vcpkg shim: the normalization oracle
// ---------------------------------------------------------------------------
//
// The shim records the generated vcpkg.json (the channel oracle) and
// fabricates a minimal triplet tree so a post-install build would resolve.
// SHIM_RECORD names the record dir; SHIM_EXIT the exit code.

static const char* k_shim_script = R"SHIM(#!/bin/bash
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
mkdir -p "$rec"
printf '%s\n' "$@" > "$rec/argv"
if [ -f vcpkg.json ]; then cp vcpkg.json "$rec/vcpkg.json"; fi
t="${SHIM_TRIPLETS:-x64-linux}"
mkdir -p "$PWD/vcpkg_installed/$t/include" "$PWD/vcpkg_installed/$t/lib/pkgconfig"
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
//
// The host fixture: a fake host-provided .pc (sysdep 1.3.1) so PKG_CONFIG_PATH
// steers host-resolvability hermetically. The manifest declares sysdep
// (host-resolvable) + vcpkgdep (never host-resolvable — a fake name no .pc
// and no system package carries).

static const char* k_manifest = R"JSON({
  "name": "chanpol",
  "deps": { "sysdep": "*", "vcpkgdep": "*" }
})JSON";

static void write_host_fixture(const std::string& root,
                               const std::string& rc_json = "") {
    write_file(root + "/pcdir/sysdep.pc",
               "prefix=/usr\nName: sysdep\nDescription: host-provided dep\n"
               "Version: 1.3.1\nCflags:\nLibs:\n");
    write_file(root + "/vcpm.json", k_manifest);
    if (!rc_json.empty()) write_file(root + "/.vcpmrc", rc_json);
}

// Does the dep ride the generated vcpkg.json (the vcpkg channel)? The
// dependencies array holds bare names (string deps) or {name,...} objects
// (features). A no-throw parse: the recorded file is vcpm-authored, but the
// oracle never trusts its own input.
static bool dep_in_generated(const std::string& record,
                             const std::string& dep) {
    std::ifstream in(record + "/vcpkg.json");
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    if (!j.contains("dependencies") || !j["dependencies"].is_array())
        return false;
    for (const auto& d : j["dependencies"]) {
        if (d.is_string() && d.get<std::string>() == dep) return true;
        if (d.is_object() && d.contains("name") && d["name"].is_string() &&
            d["name"].get<std::string>() == dep)
            return true;
    }
    return false;
}

// The install invocation, hermetic: empty VCPKG_ROOT (no probeable registry —
// the writer degrades honestly), the shim on PATH, PKG_CONFIG_PATH at the
// host fixture. --no-preflight keeps the focus on the channel logic.
static proc_result run_install(const std::string& root,
                               const std::string& shim,
                               const std::string& record,
                               const std::string& extra_flags = "") {
    return run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, record) +
               " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " install" +
               (extra_flags.empty() ? "" : " " + extra_flags) +
               " --no-preflight");
}

// ---------------------------------------------------------------------------
// 1. --use-vcpkg — the CI/docker escape hatch
// ---------------------------------------------------------------------------

static void test_use_vcpkg_forces_every_dep() {
    // sysdep IS host-resolvable (pcdir/sysdep.pc), yet --use-vcpkg forces it
    // onto the vcpkg channel: the generated manifest carries BOTH deps. The
    // system-first filter is bypassed.
    std::string root = g_tmp + "/uv-forces";
    write_host_fixture(root);
    std::string shim = make_shim(g_tmp + "/shim-uvforces");
    std::string rec = g_tmp + "/rec-uvforces";
    auto r = run_install(root, shim, rec, "--use-vcpkg");
    CHECK_MSG(r.code == 0, "install --use-vcpkg must succeed: " + r.out);
    CHECK_MSG(dep_in_generated(rec, "sysdep"),
              "--use-vcpkg must force the host-resolvable dep onto vcpkg: " +
                  r.out);
    CHECK_MSG(dep_in_generated(rec, "vcpkgdep"),
              "the vcpkg dep still rides: " + r.out);
}

static void test_default_system_first_filters_host_dep() {
    // The control: WITHOUT --use-vcpkg, the host-resolvable dep rides the
    // system channel (filtered from the generated manifest); the rest ride
    // vcpkg. This is the V2.2 default the flag overrides.
    std::string root = g_tmp + "/uv-control";
    write_host_fixture(root);
    std::string shim = make_shim(g_tmp + "/shim-uvcontrol");
    std::string rec = g_tmp + "/rec-uvcontrol";
    auto r = run_install(root, shim, rec);
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    CHECK_MSG(!dep_in_generated(rec, "sysdep"),
              "the default filters the host-resolvable dep: " + r.out);
    CHECK_MSG(dep_in_generated(rec, "vcpkgdep"),
              "the unresolvable dep still rides vcpkg: " + r.out);
}

static void test_use_vcpkg_zero_prompts() {
    // The escape hatch promises ZERO prompts: even with an "ask" resolution
    // section, --use-vcpkg never asks (the flag outranks the policy). stdin is
    // /dev/null so a wrongful prompt would EOF-decline, but the output must
    // carry no ask either.
    std::string root = g_tmp + "/uv-zeroprompt";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"sysdep": "ask"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-uvzero");
    std::string rec = g_tmp + "/rec-uvzero";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm +
                 " install --use-vcpkg --no-preflight < /dev/null");
    CHECK_MSG(r.code == 0, "install --use-vcpkg must not block or fail: " +
                               r.out);
    CHECK_MSG(r.out.find("use system or vcpkg") == std::string::npos,
              "--use-vcpkg must never prompt: " + r.out);
    CHECK_MSG(dep_in_generated(rec, "sysdep"),
              "the ask-policy dep still rides vcpkg under the flag: " +
                  r.out);
}

static void test_use_vcpkg_system_deps_pairing_dies() {
    // The pairing law: --use-vcpkg and --system-deps are opposites (force
    // vcpkg vs force host). Both at once dies naming BOTH — a silent pick is
    // a lie.
    std::string root = g_tmp + "/uv-pairing";
    write_host_fixture(root);
    std::string shim = make_shim(g_tmp + "/shim-uvpair");
    std::string rec = g_tmp + "/rec-uvpair";
    auto r = run_install(root, shim, rec, "--use-vcpkg --system-deps");
    CHECK_MSG(r.code != 0, "the contradictory pairing must die: " + r.out);
    CHECK_MSG(r.out.find("--use-vcpkg") != std::string::npos &&
                  r.out.find("--system-deps") != std::string::npos,
              "the death must name BOTH flags: " + r.out);
}

// ---------------------------------------------------------------------------
// 2. THE RESOLUTION SECTION — wire format + validation (in-process)
// ---------------------------------------------------------------------------

static vcpm::channel_policy::result load_rc(const std::string& rc_text) {
    std::string tmp = make_tmpdir();
    write_file(tmp + "/.vcpmrc", rc_text);
    auto r = vcpm::channel_policy::load(tmp + "/.vcpmrc");
    std::error_code ec;
    fs::remove_all(tmp, ec);
    return r;
}

static void test_resolution_valid_parses() {
    auto r = load_rc(R"JSON({
      "resolution": { "default": "system", "deps": { "zlib": "vcpkg" } }
    })JSON");
    CHECK_MSG(r.ok, "a valid resolution section parses: got " +
                        (r.errors.empty() ? "" : r.errors[0].message));
    CHECK_EQ(r.r.def, std::string("system"));
    CHECK_EQ(r.r.deps.count("zlib"), static_cast<size_t>(1));
    if (r.r.deps.count("zlib"))
        CHECK_EQ(r.r.deps.at("zlib"), std::string("vcpkg"));
}

static void test_resolution_absent_is_ok() {
    // No "resolution" key at all: an honest empty ruleset (the system-first
    // default), NEVER an error.
    auto r = load_rc(R"JSON({"someOtherKey": "value"})JSON");
    CHECK_MSG(r.ok, "an absent resolution section is not an error");
    CHECK_EQ(r.r.def, std::string(""));
    CHECK_EQ(r.r.deps.size(), static_cast<size_t>(0));
}

static void test_resolution_missing_file_is_ok() {
    // A missing .vcpmrc: the honest degrade (no answers yet), never an error.
    auto r = vcpm::channel_policy::load(g_tmp + "/does-not-exist/.vcpmrc");
    CHECK_MSG(r.ok, "a missing rc is not an error");
    CHECK_EQ(r.r.def, std::string(""));
}

static void test_resolution_unknown_value_dies() {
    // The closed domain: an unknown policy value dies naming the offender AND
    // the domain (the schema-driven-validation law).
    auto r = load_rc(R"JSON({"resolution": {"default": "bogus"}})JSON");
    CHECK_MSG(!r.ok, "an unknown policy value must die");
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].message.find("bogus") != std::string::npos,
              "the death names the offending value: " +
                  (r.errors.empty() ? "" : r.errors[0].message));
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].message.find("ask") != std::string::npos &&
                  r.errors[0].message.find("vcpkg") != std::string::npos &&
                  r.errors[0].message.find("system") != std::string::npos,
              "the death names the closed domain: " +
                  (r.errors.empty() ? "" : r.errors[0].message));
}

static void test_resolution_non_object_dies() {
    // "resolution" must be an object — a bare string is the license-policy
    // confusion the rename defused; it dies naming the shape.
    auto r = load_rc(R"JSON({"resolution": "system"})JSON");
    CHECK_MSG(!r.ok, "a non-object resolution section must die");
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].message.find("resolution") != std::string::npos,
              "the death names the section: " +
                  (r.errors.empty() ? "" : r.errors[0].message));
}

static void test_resolution_unknown_member_dies() {
    // Closed members: only "default" and "deps". An unknown member dies
    // naming it (the closed-shape law).
    auto r = load_rc(R"JSON({"resolution": {"foo": "system"}})JSON");
    CHECK_MSG(!r.ok, "an unknown member must die");
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].message.find("foo") != std::string::npos,
              "the death names the offender: " +
                  (r.errors.empty() ? "" : r.errors[0].message));
}

static void test_resolution_deps_non_object_dies() {
    // "deps" must be an object (the per-dep map).
    auto r = load_rc(R"JSON({"resolution": {"deps": "vcpkg"}})JSON");
    CHECK_MSG(!r.ok, "a non-object deps must die");
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].message.find("deps") != std::string::npos,
              "the death names deps: " +
                  (r.errors.empty() ? "" : r.errors[0].message));
}

static void test_resolution_dep_value_unknown_dies() {
    // A per-dep value is held to the same closed domain.
    auto r =
        load_rc(R"JSON({"resolution": {"deps": {"zlib": "nope"}}})JSON");
    CHECK_MSG(!r.ok, "an unknown per-dep value must die");
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].message.find("nope") != std::string::npos,
              "the death names the offending value: " +
                  (r.errors.empty() ? "" : r.errors[0].message));
}

// ---------------------------------------------------------------------------
// 3. THE CHANNEL DECISION (in-process — the pure decision function)
// ---------------------------------------------------------------------------

// The decision harness: a canned prompt that records how many times it fired
// and what it was asked, returning a fixed answer.
struct fake_prompt {
    int calls = 0;
    std::string last_dep;
    std::string answer;
    std::function<std::string(const std::string&)> fn() {
        return [this](const std::string& dep) -> std::string {
            ++calls;
            last_dep = dep;
            return answer;
        };
    }
};

static void test_decide_use_vcpkg_wins() {
    // --use-vcpkg outranks EVERY policy: even "system" rides vcpkg, and no
    // prompt fires.
    vcpm::channel_policy::rules r;
    r.def = "system";
    r.deps["zlib"] = "system";
    fake_prompt fp;
    fp.answer = "s";
    std::string err;
    auto ch = vcpm::channel_policy::decide(
        r, "zlib", true, /*use_vcpkg=*/true, /*tty=*/true, /*ci=*/false,
        fp.fn(), err);
    CHECK_EQ(ch, std::string("vcpkg"));
    CHECK_EQ(fp.calls, 0);
    CHECK_MSG(err.empty(), "no error under --use-vcpkg: " + err);
}

static void test_decide_vcpkg_policy() {
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "vcpkg";
    std::string err;
    auto ch = vcpm::channel_policy::decide(r, "zlib", true, false, true,
                                           false, fake_prompt{}.fn(), err);
    CHECK_EQ(ch, std::string("vcpkg"));
    CHECK_MSG(err.empty(), "no error: " + err);
}

static void test_decide_system_policy_resolvable() {
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "system";
    std::string err;
    auto ch = vcpm::channel_policy::decide(r, "zlib", true, false, false,
                                           false, fake_prompt{}.fn(), err);
    CHECK_EQ(ch, std::string("system"));
    CHECK_MSG(err.empty(), "no error when the host resolves: " + err);
}

static void test_decide_system_policy_unresolvable_dies() {
    // The policy is explicit ("system"), the reality is not (the host cannot
    // resolve): DIE naming the dep + the channel. Never a silent fall-through
    // to vcpkg.
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "system";
    std::string err;
    auto ch = vcpm::channel_policy::decide(r, "zlib", false, false, false,
                                           false, fake_prompt{}.fn(), err);
    CHECK_MSG(ch.empty(), "the contradiction must yield no channel");
    CHECK_MSG(!err.empty(), "the contradiction must carry a diagnostic");
    CHECK_MSG(err.find("zlib") != std::string::npos,
              "the diagnostic names the dep: " + err);
    CHECK_MSG(err.find("system") != std::string::npos,
              "the diagnostic names the channel: " + err);
}

static void test_decide_absent_is_system_first() {
    // Absent policy: the V2.2 system-first default. Host resolves -> system;
    // else vcpkg. No prompt.
    vcpm::channel_policy::rules r;
    fake_prompt fp;
    std::string err;
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", true, false, true, false,
                                          fp.fn(), err),
             std::string("system"));
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", false, false, true, false,
                                          fp.fn(), err),
             std::string("vcpkg"));
    CHECK_EQ(fp.calls, 0);
}

static void test_decide_per_dep_wins_over_global() {
    vcpm::channel_policy::rules r;
    r.def = "system";
    r.deps["zlib"] = "vcpkg";
    std::string err;
    // zlib has an explicit "vcpkg"; the global "system" must not override it.
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", true, false, false, false,
                                          fake_prompt{}.fn(), err),
             std::string("vcpkg"));
    // An unlisted dep falls to the global.
    CHECK_EQ(vcpm::channel_policy::decide(r, "other", true, false, false, false,
                                          fake_prompt{}.fn(), err),
             std::string("system"));
}

static void test_decide_ask_tty_answer_v() {
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "ask";
    fake_prompt fp;
    fp.answer = "v";
    std::string err;
    auto ch = vcpm::channel_policy::decide(r, "zlib", false, false,
                                           /*tty=*/true, /*ci=*/false,
                                           fp.fn(), err);
    CHECK_EQ(ch, std::string("vcpkg"));
    CHECK_EQ(fp.calls, 1);
    CHECK_EQ(fp.last_dep, std::string("zlib"));
    CHECK_MSG(err.empty(), "no error: " + err);
}

static void test_decide_ask_tty_answer_s() {
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "ask";
    fake_prompt fp;
    fp.answer = "s";
    std::string err;
    // "system" answered, host resolves -> system.
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", true, false, true, false,
                                          fp.fn(), err),
             std::string("system"));
    CHECK_EQ(fp.calls, 1);
    // "system" answered, host CANNOT resolve -> die (the answer is a promise
    // the host must keep).
    err.clear();
    auto ch = vcpm::channel_policy::decide(r, "zlib", false, false, true,
                                           false, fp.fn(), err);
    CHECK_MSG(ch.empty(), "answering system without host support must die");
    CHECK_MSG(!err.empty(), "the death carries a diagnostic");
}

static void test_decide_ask_decline_falls_back_to_global() {
    // A decline (EOF/empty) falls back per config: the global default.
    vcpm::channel_policy::rules r;
    r.def = "vcpkg";
    r.deps["zlib"] = "ask";
    fake_prompt fp;
    fp.answer = ""; // decline
    std::string err;
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", false, false, true, false,
                                          fp.fn(), err),
             std::string("vcpkg"));
    CHECK_EQ(fp.calls, 1);
}

static void test_decide_ask_decline_falls_back_system_first() {
    // No global default: a decline falls back to the system-first default.
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "ask";
    fake_prompt fp;
    fp.answer = ""; // decline
    std::string err;
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", true, false, true, false,
                                          fp.fn(), err),
             std::string("system"));
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", false, false, true, false,
                                          fp.fn(), err),
             std::string("vcpkg"));
}

static void test_decide_ask_non_tty_never_prompts() {
    // THE NEVER-HANGS LAW: non-TTY stdin -> the prompt NEVER fires; the
    // fallback stands. (A TTY-only privilege.)
    vcpm::channel_policy::rules r;
    r.def = "vcpkg";
    r.deps["zlib"] = "ask";
    fake_prompt fp;
    fp.answer = "s"; // would decide system IF it fired
    std::string err;
    auto ch = vcpm::channel_policy::decide(r, "zlib", true, false,
                                           /*tty=*/false, /*ci=*/false,
                                           fp.fn(), err);
    CHECK_EQ(fp.calls, 0); // the prompt never fired
    CHECK_EQ(ch, std::string("vcpkg")); // the global fallback
    CHECK_MSG(err.empty(), "no error: " + err);
}

static void test_decide_ask_ci_never_prompts() {
    // CI set -> the prompt NEVER fires (over-blocking is the safe direction),
    // even on a TTY.
    vcpm::channel_policy::rules r;
    r.def = "system";
    r.deps["zlib"] = "ask";
    fake_prompt fp;
    fp.answer = "v";
    std::string err;
    auto ch = vcpm::channel_policy::decide(r, "zlib", true, false,
                                           /*tty=*/true, /*ci=*/true, fp.fn(),
                                           err);
    CHECK_EQ(fp.calls, 0);
    CHECK_EQ(ch, std::string("system")); // the global fallback
}

static void test_decide_ask_no_prompt_accessor_falls_back() {
    // No prompt accessor (the fail-fast face): the fallback stands, never a
    // block.
    vcpm::channel_policy::rules r;
    r.deps["zlib"] = "ask";
    std::string err;
    CHECK_EQ(vcpm::channel_policy::decide(r, "zlib", true, false, true, false,
                                          {}, err),
             std::string("system")); // system-first default
}

// ---------------------------------------------------------------------------
// 4. THE POLICY HONORED AT INSTALL (subprocess)
// ---------------------------------------------------------------------------

static void test_install_vcpkg_policy_honored() {
    // sysdep IS host-resolvable, but the resolution section says "vcpkg": it
    // rides vcpkg (the generated manifest carries it).
    std::string root = g_tmp + "/inst-vcpkgpol";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"sysdep": "vcpkg"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-instvcpkg");
    std::string rec = g_tmp + "/rec-instvcpkg";
    auto r = run_install(root, shim, rec);
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    CHECK_MSG(dep_in_generated(rec, "sysdep"),
              "the vcpkg-policy dep must ride vcpkg despite the host: " +
                  r.out);
}

static void test_install_system_policy_honored() {
    // sysdep is host-resolvable and the policy says "system": it is filtered
    // from the generated manifest (the pkg-config channel).
    std::string root = g_tmp + "/inst-syspol";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"sysdep": "system"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-instsys");
    std::string rec = g_tmp + "/rec-instsys";
    auto r = run_install(root, shim, rec);
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);
    CHECK_MSG(!dep_in_generated(rec, "sysdep"),
              "the system-policy dep must ride the host channel: " + r.out);
}

static void test_install_system_policy_unresolvable_dies() {
    // The policy says "system" for a dep the host CANNOT resolve: install dies
    // naming the dep + the channel (the explicit-policy-against-reality
    // contradiction).
    std::string root = g_tmp + "/inst-sysdie";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"vcpkgdep": "system"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-instsysdie");
    std::string rec = g_tmp + "/rec-instsysdie";
    auto r = run_install(root, shim, rec);
    CHECK_MSG(r.code != 0, "the system-policy contradiction must die: " +
                               r.out);
    CHECK_MSG(r.out.find("vcpkgdep") != std::string::npos,
              "the death names the dep: " + r.out);
    CHECK_MSG(r.out.find("system") != std::string::npos,
              "the death names the channel: " + r.out);
}

static void test_install_ask_non_tty_never_blocks() {
    // THE NEVER-HANGS LAW at the CLI: an "ask" policy on a non-TTY stdin
    // (piped /dev/null) NEVER blocks — the run completes on the fallback. The
    // timeout is belt-and-suspenders: a wrongful block would exit 124.
    std::string root = g_tmp + "/inst-askntty";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"sysdep": "ask"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-instask");
    std::string rec = g_tmp + "/rec-instask";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + timeout_guard() +
                 g_vcpm +
                 " install --no-preflight < /dev/null");
    CHECK_MSG(r.code != 124, "an ask on a non-TTY must never hang: " + r.out);
    CHECK_MSG(r.code == 0, "the fallback install must succeed: " + r.out);
    // The fallback is system-first: sysdep (host-resolvable) rides system.
    CHECK_MSG(!dep_in_generated(rec, "sysdep"),
              "the ask fallback is system-first (sysdep rides system): " +
                  r.out);
}

static void test_install_ask_falls_back_to_global() {
    // The "ask" dep declines to a non-TTY fallback; the GLOBAL default ("vcpkg"
    // here) decides: sysdep rides vcpkg despite the host.
    std::string root = g_tmp + "/inst-askglobal";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"default": "vcpkg", "deps": {"sysdep": "ask"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-instaskg");
    std::string rec = g_tmp + "/rec-instaskg";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + timeout_guard() +
                 g_vcpm +
                 " install --no-preflight < /dev/null");
    CHECK_MSG(r.code != 124, "must never hang: " + r.out);
    CHECK_MSG(r.code == 0, "the fallback install must succeed: " + r.out);
    CHECK_MSG(dep_in_generated(rec, "sysdep"),
              "the ask fell back to the global vcpkg default: " + r.out);
}

// ---------------------------------------------------------------------------
// 5. PROVENANCE REFLECTS THE POLICY (subprocess doctor)
// ---------------------------------------------------------------------------

static void test_doctor_provenance_vcpkg_policy() {
    // sysdep is host-resolvable, but the policy says "vcpkg": doctor reports
    // the vcpkg channel (the policy drove the resolution, not the host).
    std::string root = g_tmp + "/doc-vcpkgpol";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"sysdep": "vcpkg"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-docvcpkg");
    std::string rec = g_tmp + "/rec-docvcpkg";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed: " + r.out);
    CHECK_MSG(r.out.find("sysdep: vcpkg") != std::string::npos,
              "the vcpkg-policy dep must report vcpkg: " + r.out);
    CHECK_MSG(r.out.find("sysdep: system") == std::string::npos,
              "the policy must not report system: " + r.out);
}

static void test_doctor_provenance_system_policy() {
    // The policy says "system" and the host resolves: doctor reports system.
    std::string root = g_tmp + "/doc-syspol";
    write_host_fixture(
        root,
        R"JSON({"resolution": {"deps": {"sysdep": "system"}}})JSON");
    std::string shim = make_shim(g_tmp + "/shim-docsys");
    std::string rec = g_tmp + "/rec-docsys";
    auto r = run("cd " + root + " && VCPKG_ROOT= " + shim_env(shim, rec) +
                 " PKG_CONFIG_PATH=" + root + "/pcdir " + g_vcpm + " doctor");
    CHECK_MSG(r.code == 0, "doctor must succeed: " + r.out);
    CHECK_MSG(r.out.find("sysdep: system 1.3.1") != std::string::npos,
              "the system-policy dep must report system + version: " + r.out);
}

// ---------------------------------------------------------------------------
// 6. THE RESOLUTION SECTION IS NOT A CONFIG ENTRY (in-process)
// ---------------------------------------------------------------------------

static void test_resolution_section_is_not_a_config_entry() {
    // The V24 contract: the config loader (env > .vcpmrc > default > prompt)
    // reads a FLAT string map and dies on a non-string value. The reserved
    // "resolution" section (an object) must be SKIPPED — a declared config
    // entry still resolves beside it.
    std::string tmp = make_tmpdir();
    write_file(tmp + "/.vcpmrc",
               R"JSON({
                 "resolution": { "default": "system", "deps": { "zlib": "vcpkg" } },
                 "tool": "/typed/value"
               })JSON");
    std::map<std::string, vcpm::manifest::config_entry> entries;
    vcpm::manifest::config_entry tool;
    tool.env = "MY_TOOL";
    tool.prompt = "Tool";
    tool.type = "string";
    entries["tool"] = tool;
    auto env_get = [](const std::string&) -> std::string { return ""; };
    auto r = vcpm::config::resolve(entries, tmp + "/.vcpmrc", env_get);
    CHECK_MSG(r.ok, "the resolution section must not break the config loader: " +
                        (r.errors.empty() ? "" : r.errors[0].message));
    CHECK_EQ(r.values.size(), static_cast<size_t>(1));
    if (!r.values.empty()) {
        CHECK_EQ(r.values[0].key, std::string("tool"));
        CHECK_EQ(r.values[0].value, std::string("/typed/value"));
        CHECK_EQ(r.values[0].source, std::string("vcpmrc"));
    }
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

static void test_resolution_section_survives_config_persistence() {
    // THE PERSISTENCE LAW: a prompted answer persists to .vcpmrc (merge,
    // never clobber). The reserved "resolution" section is PART of the answer
    // book — it must survive the persistence, not be silently dropped by the
    // flat-string rewrite. A channel policy that vanishes when the user runs
    // `vcpm config` is a data-loss bug.
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    write_file(rc, R"JSON({
      "resolution": { "default": "system", "deps": { "zlib": "vcpkg" } }
    })JSON");
    std::map<std::string, vcpm::manifest::config_entry> entries;
    vcpm::manifest::config_entry tool;
    tool.env = "MY_TOOL";
    tool.prompt = "Tool";
    tool.type = "string";
    tool.required = true; // resolves nowhere -> prompts -> persists
    entries["tool"] = tool;
    auto env_get = [](const std::string&) -> std::string { return ""; };
    auto prompt = [](const vcpm::manifest::config_entry&) -> std::string {
        return "/typed/value";
    };
    auto r = vcpm::config::resolve(entries, rc, env_get, prompt);
    CHECK_MSG(r.ok, "the prompted resolution succeeds: " +
                        (r.errors.empty() ? "" : r.errors[0].message));
    // The persisted rc must STILL carry the resolution section.
    std::ifstream in(rc);
    std::ostringstream ss;
    ss << in.rdbuf();
    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    CHECK_MSG(!j.is_discarded(), "the persisted rc parses");
    CHECK_MSG(j.is_object() && j.contains("resolution"),
              "the resolution section must survive config persistence");
    if (j.is_object() && j.contains("resolution")) {
        CHECK_MSG(j["resolution"].is_object() &&
                      j["resolution"].contains("deps") &&
                      j["resolution"]["deps"].is_object() &&
                      j["resolution"]["deps"].contains("zlib"),
                  "the resolution deps must survive intact");
    }
    // The prompted answer is also there (merge, never clobber).
    CHECK_MSG(j.is_object() && j.contains("tool") &&
                  j["tool"] == "/typed/value",
              "the prompted answer persisted beside the section");
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

// ---------------------------------------------------------------------------
// 7. the install suggestion (V2.3-R2): the exact command, suggest-only
// ---------------------------------------------------------------------------
//
// THE PM LAW, suggest-only: the QUERY side is elevation-free and vcpm runs it
// freely (the probes already do); the INSTALL side needs root, so vcpm NEVER
// runs it — it prints the exact, copy-pasteable command and leaves execution
// to the user. pm_install_command builds that command per manager; an Unknown
// manager degrades to "" (the honest absence, never a fabricated command).

static void test_pm_install_command_exact() {
    using vcpm::hostdeps::PkgManager;
    CHECK_EQ(vcpm::hostdeps::pm_install_command(
                 PkgManager::Pacman, "autoconf automake libtool"),
             std::string("sudo pacman -S autoconf automake libtool"));
    CHECK_EQ(vcpm::hostdeps::pm_install_command(
                 PkgManager::Apt, "libx11-dev libgl1-mesa-dev"),
             std::string("sudo apt install libx11-dev libgl1-mesa-dev"));
    CHECK_EQ(vcpm::hostdeps::pm_install_command(
                 PkgManager::Dnf, "mesa-libGL-devel"),
             std::string("sudo dnf install mesa-libGL-devel"));
    CHECK_EQ(vcpm::hostdeps::pm_install_command(
                 PkgManager::Brew, "pkg-config sdl2"),
             std::string("brew install pkg-config sdl2"));
    CHECK_EQ(vcpm::hostdeps::pm_install_command(PkgManager::Unknown, "foo"),
             std::string(""));
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();

    // 1. --use-vcpkg
    test_use_vcpkg_forces_every_dep();
    test_default_system_first_filters_host_dep();
    test_use_vcpkg_zero_prompts();
    test_use_vcpkg_system_deps_pairing_dies();

    // 2. resolution wire + validation
    test_resolution_valid_parses();
    test_resolution_absent_is_ok();
    test_resolution_missing_file_is_ok();
    test_resolution_unknown_value_dies();
    test_resolution_non_object_dies();
    test_resolution_unknown_member_dies();
    test_resolution_deps_non_object_dies();
    test_resolution_dep_value_unknown_dies();

    // 3. channel decision
    test_decide_use_vcpkg_wins();
    test_decide_vcpkg_policy();
    test_decide_system_policy_resolvable();
    test_decide_system_policy_unresolvable_dies();
    test_decide_absent_is_system_first();
    test_decide_per_dep_wins_over_global();
    test_decide_ask_tty_answer_v();
    test_decide_ask_tty_answer_s();
    test_decide_ask_decline_falls_back_to_global();
    test_decide_ask_decline_falls_back_system_first();
    test_decide_ask_non_tty_never_prompts();
    test_decide_ask_ci_never_prompts();
    test_decide_ask_no_prompt_accessor_falls_back();

    // 4. policy honored at install
    test_install_vcpkg_policy_honored();
    test_install_system_policy_honored();
    test_install_system_policy_unresolvable_dies();
    test_install_ask_non_tty_never_blocks();
    test_install_ask_falls_back_to_global();

    // 5. provenance
    test_doctor_provenance_vcpkg_policy();
    test_doctor_provenance_system_policy();

    // 6. config loader tolerance
    test_resolution_section_is_not_a_config_entry();
    test_resolution_section_survives_config_persistence();

    // 7. the install suggestion (V2.3-R2): the exact command, suggest-only
    test_pm_install_command_exact();

    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    return harness::summary("test_channel_policy");
}