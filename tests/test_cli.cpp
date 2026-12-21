// tests/test_cli.cpp — the CLI surface of the config loader.
//
// The loader (src/vcpm/config.hpp) is tested in-process by test_config;
// THIS suite drives the REAL binary as a subprocess — the verb dispatch, the
// gate wiring (non-TTY -> never blocks), the --check/--non-interactive
// preflight, the doctor integration, and the usage text.
//
// The laws pinned here:
//   1. NON-TTY NEVER BLOCKS — stdin from /dev/null is not a TTY: `vcpm
//      config` fail-fasts on a required miss, it never prompts (the
//      gate, wired into the CLI).
//   2. --check / --non-interactive — the CI preflight: never prompts,
//      reports every resolved key with provenance, exits nonzero on a
//      required miss.
//   3. DOCTOR SURFACES CONFIG — missing config keys ride alongside the host
//      prerequisites (doctor reports; it does not interact).
//   4. HONEST MESSAGE — no config block declared is not an error.
//   5. USAGE — the config verb is listed.
//
// In tests, magic numbers are evidence. Every literal below is a claim.

#include "harness.hpp"

#include <sys/wait.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house style, same as the other suites)
// ---------------------------------------------------------------------------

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

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v24cli-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

static void rm_tree(const std::string& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
}

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// A required path key (no default — it MUST resolve) + an optional one
// carrying a default.
static const char* k_manifest_config = R"JSON({
  "name": "fixture",
  "config": {
    "vulkanSdk": {
      "env": "VULKAN_SDK",
      "prompt": "Path to Vulkan SDK",
      "type": "path",
      "required": true
    },
    "vitaSdk": {
      "env": "VITASDK",
      "prompt": "Path to VitaSDK installation",
      "type": "path",
      "default": "~/.local/share/vitasdk"
    }
  }
})JSON";

static const char* k_manifest_no_config = R"JSON({
  "name": "fixture"
})JSON";

// ---------------------------------------------------------------------------
// 1. non-TTY -> the verb NEVER blocks: fail-fast naming key + env + .vcpmrc
// ---------------------------------------------------------------------------

static void test_config_verb_non_tty_never_blocks() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", k_manifest_config);
    unsetenv("VULKAN_SDK");
    unsetenv("VITASDK");
    // stdin = /dev/null: NOT a TTY — the gate must never prompt here.
    const auto r = run("cd " + root + " && " + g_vcpm + " config < /dev/null");
    CHECK_MSG(r.code != 0, "a required miss fails fast (nonzero exit)");
    CHECK_MSG(r.out.find("vulkanSdk") != std::string::npos,
              "the diagnostic names the config key");
    CHECK_MSG(r.out.find("VULKAN_SDK") != std::string::npos,
              "the diagnostic names the env var");
    CHECK_MSG(r.out.find(".vcpmrc") != std::string::npos,
              "the diagnostic names .vcpmrc");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// 2. --check: the CI preflight — never prompts, fails fast on a required miss
// ---------------------------------------------------------------------------

static void test_config_check_preflight() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", k_manifest_config);
    unsetenv("VULKAN_SDK");
    const auto r =
        run("cd " + root + " && " + g_vcpm + " config --check < /dev/null");
    CHECK_MSG(r.code != 0, "--check fails fast on a required miss");
    CHECK_MSG(r.out.find("vulkanSdk") != std::string::npos,
              "the diagnostic names the config key");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// 3. env-resolved config passes preflight, with provenance on every line
// ---------------------------------------------------------------------------

static void test_config_env_resolves() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", k_manifest_config);
    setenv("VULKAN_SDK", "/opt/vulkan-sdk", 1);
    unsetenv("VITASDK");
    const auto r =
        run("cd " + root + " && " + g_vcpm + " config --check < /dev/null");
    CHECK_MSG(r.code == 0, "env-resolved config passes preflight");
    CHECK_MSG(r.out.find("vulkanSdk = /opt/vulkan-sdk") != std::string::npos,
              "the report shows the value");
    CHECK_MSG(r.out.find("from env") != std::string::npos,
              "the report shows provenance");
    CHECK_MSG(r.out.find("from default") != std::string::npos,
              "the default key resolves too");
    unsetenv("VULKAN_SDK");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// 4. .vcpmrc-resolved config passes preflight
// ---------------------------------------------------------------------------

static void test_config_rc_resolves() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", k_manifest_config);
    write_file(root + "/.vcpmrc", R"JSON({"vulkanSdk": "/from/rc"})JSON");
    unsetenv("VULKAN_SDK");
    const auto r =
        run("cd " + root + " && " + g_vcpm + " config --check < /dev/null");
    CHECK_MSG(r.code == 0, "rc-resolved config passes preflight");
    CHECK_MSG(r.out.find("from vcpmrc") != std::string::npos,
              "provenance names vcpmrc");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// 5. no config block declared: honest message, zero exit
// ---------------------------------------------------------------------------

static void test_config_no_block_declared() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", k_manifest_no_config);
    const auto r =
        run("cd " + root + " && " + g_vcpm + " config --check < /dev/null");
    CHECK_MSG(r.code == 0, "no config block is not an error");
    CHECK_MSG(r.out.find("no config block") != std::string::npos,
              "the honest message rides");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// 6. doctor surfaces missing config keys alongside the host prerequisites
// ---------------------------------------------------------------------------

static void test_doctor_surfaces_missing_config() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", k_manifest_config);
    unsetenv("VULKAN_SDK");
    const auto r = run("cd " + root + " && " + g_vcpm + " doctor < /dev/null");
    CHECK_MSG(r.code != 0, "doctor exits nonzero with a missing config key");
    CHECK_MSG(r.out.find("vulkanSdk") != std::string::npos,
              "doctor names the missing config key");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// 7. usage lists the config verb
// ---------------------------------------------------------------------------

static void test_config_usage_lists_verb() {
    const auto r = run(g_vcpm + " --help");
    CHECK_MSG(r.out.find("config [--check|--non-interactive]") !=
                      std::string::npos,
              "usage lists the config verb");
}

// ---------------------------------------------------------------------------
// 8. usage lists the global flags
// ---------------------------------------------------------------------------
//
// The flags the dispatch strips before verb dispatch are real citizens of
// the CLI; the help text owes the user their names.

static void test_usage_lists_global_flags() {
    const auto r = run(g_vcpm + " --help");
    for (const char* flag : {"--system-deps", "--use-vcpkg", "--offline",
                             "--respect-env", "--sanitize", "--lto",
                             "--coverage", "--lint"}) {
        CHECK_MSG(r.out.find(flag) != std::string::npos,
                  std::string("usage lists ") + flag);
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
    test_config_verb_non_tty_never_blocks();
    test_config_check_preflight();
    test_config_env_resolves();
    test_config_rc_resolves();
    test_config_no_block_declared();
    test_doctor_surfaces_missing_config();
    test_config_usage_lists_verb();
    test_usage_lists_global_flags();
    return harness::summary("test_cli");
}