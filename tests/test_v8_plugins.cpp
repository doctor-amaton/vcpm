// tests/test_v8_plugins.cpp — the V8 contract: extendable build plugins.
//
// The laws pinned here (MILESTONES.md V8):
//
//   1. PLUGIN DISCOVERY — a top-level "plugins" array declares plugin
//      entries: bare names resolve to PATH executables ("vcpm-plugin-<name>"),
//      path entries are repo-relative executables whose derived name is the
//      basename minus the "vcpm-plugin-" prefix. Duplicate derived names die
//      at parse time. A target whose "type" is not app|lib|test|custom MUST
//      name a declared plugin — that binding is schema-driven, at parse time.
//   2. OPEN CONFIG, CLOSED PROTOCOL — a plugin target's fields are the
//      plugin's business: vcpm forwards the RAW target object as "config" and
//      imposes nothing (no closed-target-field gate, no src requirement, no
//      deps cross-target law). The stdio protocol itself IS closed:
//      api_version must be 1; rules/edges/exported_outputs are required;
//      required_tools/system_dependencies are optional; unknown response
//      fields die with precise diagnostics.
//   3. PROVENANCE — lowered ninja rules carry provenance comments; plugin
//      failures name the target, the plugin, and the exit code; the plugin's
//      stderr rides into the diagnostic.
//   4. THE RULE NAMESPACE IS SHARED — a plugin rule dedups with identical
//      (name, command); same name + different command is an error; rule names
//      colliding with vcpm built-ins (cxx/ar/link/solink) or with
//      custom_<target> rules die at generation time.
//   5. AFTER IS UNIVERSAL — plugin outputs join target_outputs: downstream
//      "after" order-only wiring, the "all" phony, and the output-collision
//      scan all see them, exactly like compiled targets.
//   6. REQUIRED TOOLS ARE PROBED — a response demanding a tool that is not on
//      PATH dies before ninja runs, naming plugin + tool.
//   7. REGENERATION — plugins are invoked on EVERY generation: N `vcpm build`
//      invocations produce N plugin calls; editing a plugin changes the next
//      build.ninja. No caching, no staleness.
//
// E2E tests compile and run real binaries with the real ninja. Magic numbers
// are evidence; every literal below is a claim the implementation must honor.

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// ---------------------------------------------------------------------------
// globals & helpers (the V6/V7 idiom: harness macros, popen capture, mkdtemp)
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                  // per-run fixture dir
static std::string g_stub_bin;              // fabricated vcpm-plugin-* home
static std::string g_orig_path;             // the real PATH, for containment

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

static void write_exec(const std::string& path, const std::string& contents) {
    write_file(path, contents);
    chmod(path.c_str(), 0755);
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
    char tmpl[] = "/tmp/vcpm-v8-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

static int count_occurrences(const std::string& hay, const std::string& needle) {
    int n = 0;
    size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
}

// PATH containment: bare-name plugin resolution searches the vcpm process's
// PATH. Tests that demand discovery add the stub bin; tests that demand the
// "not found" honesty remove it. Every test sets its own PATH at the setup
// chokepoint (the hermeticity law).
static void stub_on_path() {
    setenv("PATH", (g_stub_bin + ":" + g_orig_path).c_str(), 1);
}
static void stub_off_path() { setenv("PATH", g_orig_path.c_str(), 1); }

// A script plugin: sinks its stdin payload to `sink` (empty = /dev/null),
// prints `response` on stdout, optionally shouts `stderr_text` and exits
// nonzero. The heredoc is quoted-delim: byte-exact, no shell expansion.
static void make_script_plugin(const std::string& path,
                               const std::string& response,
                               const std::string& sink = "",
                               int code = 0,
                               const std::string& stderr_text = "") {
    std::string s = "#!/bin/sh\n";
    s += "cat > \"" + (sink.empty() ? std::string("/dev/null") : sink) +
         "\"\n";
    if (!stderr_text.empty())
        s += "printf '%s\\n' \"" + stderr_text + "\" 1>&2\n";
    if (code != 0) s += "exit " + std::to_string(code) + "\n";
    s += "cat <<'V8_PLUGIN_RESPONSE_EOF'\n" + response +
         "\nV8_PLUGIN_RESPONSE_EOF\n";
    write_exec(path, s);
}

// The canonical echo1 response: one rule, one edge with vars, one exported
// output, empty optional channels. Tests that need variations build their own.
static const char* k_echo1_response = R"JSON({
  "api_version": 1,
  "rules": [{"name": "echo_rule", "command": "mkdir -p .build/gen && cp $in $out",
             "description": "ECHO $out"}],
  "edges": [{"outputs": [".build/gen/thing.txt"], "rule": "echo_rule",
             "inputs": ["plugin_input.txt"], "vars": {"purpose": "evidence"}}],
  "exported_outputs": [".build/gen/thing.txt"],
  "required_tools": [],
  "system_dependencies": []
})JSON";

// ---------------------------------------------------------------------------
// schema: the "plugins" top-level field
// ---------------------------------------------------------------------------

static void test_schema_plugins_shapes() {
    stub_off_path();
    // Not an array.
    {
        const std::string root = g_tmp + "/plugins-not-array";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": "echo1"})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "plugins must be an array");
        CHECK_MSG(r.out.find("plugins") != std::string::npos,
                  "the diagnostic names the field");
    }
    // Non-string entry.
    {
        const std::string root = g_tmp + "/plugins-nonstring";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": [42]})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "plugins entries must be strings");
    }
    // Empty entry.
    {
        const std::string root = g_tmp + "/plugins-empty";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": [""]})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "empty plugin entries die");
    }
    // The closed top-level schema still bites for OTHER unknown fields.
    {
        const std::string root = g_tmp + "/plugins-unknown-still-dies";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["x"], "bogus": 1})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "unknown top-level fields still die");
        CHECK_MSG(r.out.find("bogus") != std::string::npos,
                  "the diagnostic names the offender");
    }
}

static void test_schema_duplicate_plugin_names() {
    stub_off_path();
    // Same bare name twice.
    {
        const std::string root = g_tmp + "/plugins-dup-bare";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1", "echo1"]})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "a plugin declared twice dies");
        CHECK_MSG(r.out.find("echo1") != std::string::npos,
                  "the diagnostic names the plugin");
    }
    // Derived-name collision: bare "glsl" vs path entry whose basename IS
    // "vcpm-plugin-glsl" -> both derive the name "glsl".
    {
        const std::string root = g_tmp + "/plugins-dup-derived";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["glsl", "./tools/vcpm-plugin-glsl"]})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0,
                  "bare name and vcpm-plugin- prefixed path entry collide");
        CHECK_MSG(r.out.find("glsl") != std::string::npos,
                  "the diagnostic names the derived name");
    }
}

static void test_schema_plugin_type_binding() {
    stub_off_path();
    // An undeclared plugin type dies at parse time, with the hint.
    {
        const std::string root = g_tmp + "/bind-undeclared";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "targets": {
                     "shaders": {"type": "glsl", "inputs": ["a.glsl"]}
                   }})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "an undeclared plugin type dies");
        CHECK_MSG(r.out.find("glsl") != std::string::npos,
                  "the diagnostic names the type");
        CHECK_MSG(r.out.find("plugins") != std::string::npos,
                  "the diagnostic points at the plugins array");
    }
    // Declaring the plugin makes the type legal.
    {
        const std::string root = g_tmp + "/bind-declared";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["glsl"], "targets": {
                     "shaders": {"type": "glsl", "inputs": ["a.glsl"]}
                   }})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code == 0, "a declared plugin type validates: " + r.out);
    }
    // Path-entry binding: the derived name (basename minus vcpm-plugin-) is
    // the type. An entry WITHOUT the prefix derives its basename as-is.
    {
        const std::string root = g_tmp + "/bind-path-form";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["./tools/vcpm-plugin-atlas",
                                                    "./tools/mypipeline"],
                   "targets": {
                     "a": {"type": "atlas"},
                     "b": {"type": "mypipeline"}
                   }})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code == 0, "path-form plugin names bind as types: " + r.out);
    }
    // A type that matches NEITHER a built-in NOR a plugin dies.
    {
        const std::string root = g_tmp + "/bind-mismatch";
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["glsl"], "targets": {
                     "shaders": {"type": "glslx"}
                   }})JSON");
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_MSG(r.code != 0, "glslx is not glsl: binding is exact");
    }
}

static void test_schema_plugin_target_open_config() {
    stub_off_path();
    // A plugin target's fields are the plugin's business: cmd/inputs/outputs/
    // src/linkage/deps all ride through as config without vcpm judgment. No
    // closed-target-field gate, no custom-channel gate, no src requirement, no
    // deps cross-target law.
    const std::string root = g_tmp + "/open-config";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "weird": {"type": "echo1",
                          "cmd": "echo $in $out",
                          "inputs": ["x"], "outputs": [".build/gen/y"],
                          "src": ["nonexistent/*.cpp"],
                          "deps": ["ghost-lib"],
                          "linkage": "shared",
                          "out_dir": ".build/gen",
                          "stage": "auto",
                          "optimize": true}
               }})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.code == 0, "plugin targets carry open config: " + r.out);
}

static void test_validate_remains_schema_only() {
    stub_off_path();
    // `vcpm validate` is the pure schema gate: a manifest declaring a plugin
    // whose executable does not exist anywhere still validates. Resolution is
    // a runtime concern (the process environment decides what exists).
    const std::string root = g_tmp + "/validate-pure";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["nowhere-plugin"], "targets": {
                 "t": {"type": "nowhere-plugin"}
               }})JSON");
    const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.code == 0, "validate never touches the filesystem: " + r.out);
}

// ---------------------------------------------------------------------------
// resolution: bare names via PATH, path entries via the repo
// ---------------------------------------------------------------------------

static void test_bare_plugin_resolution() {
    // The bare name resolves to vcpm-plugin-<name> on PATH.
    stub_on_path();
    const std::string root = g_tmp + "/bare-found";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", k_echo1_response);
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "a PATH-resolvable plugin builds: " + r.out);
    CHECK_MSG(file_exists(root + "/.build/gen/thing.txt"),
              "the plugin's edge ran and produced its output");
    // The same manifest WITHOUT the stub on PATH dies honestly.
    stub_off_path();
    const auto r2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r2.code != 0, "an unresolvable bare plugin dies");
    CHECK_MSG(r2.out.find("vcpm-plugin-echo1") != std::string::npos,
              "the diagnostic names the executable sought");
}

static void test_path_plugin_resolution() {
    stub_off_path();
    const std::string root = g_tmp + "/path-form";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["./tools/vcpm-plugin-atlas"],
               "targets": {"thing": {"type": "atlas"}}})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    // Missing file.
    const auto r1 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r1.code != 0, "a missing plugin file dies");
    CHECK_MSG(r1.out.find("./tools/vcpm-plugin-atlas") != std::string::npos,
              "the diagnostic names the entry");
    // Present but not executable.
    write_file(root + "/tools/vcpm-plugin-atlas", "#!/bin/sh\nexit 0\n");
    const auto r2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r2.code != 0, "a non-executable plugin dies");
    CHECK_MSG(r2.out.find("executable") != std::string::npos,
              "the diagnostic says why");
    // Executable: builds.
    make_script_plugin(root + "/tools/vcpm-plugin-atlas", k_echo1_response);
    const auto r3 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r3.code == 0, "a path-form plugin builds: " + r3.out);
}

// ---------------------------------------------------------------------------
// the stdio protocol: payload in, closed response out
// ---------------------------------------------------------------------------

static void test_stdin_payload_shape() {
    stub_on_path();
    const std::string root = g_tmp + "/payload";
    const std::string sink = root + "/payload.json";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", k_echo1_response,
                       sink);
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "std": "c++20", "optimize": 2,
               "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1", "out_dir": ".build/gen",
                          "stage": "auto", "optimize": true}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "the build with payload capture succeeds: " + r.out);
    const std::string raw = read_file(sink);
    CHECK_MSG(!raw.empty(), "the plugin received a stdin payload");
    const auto p = json::parse(raw, nullptr, false);
    CHECK(p.is_object());
    if (!p.is_object()) return;
    CHECK_EQ(p.value("api_version", 0), 1);
    CHECK_MSG(p.contains("project_root"), "payload carries project_root");
    CHECK_MSG(fs::path(p["project_root"].get<std::string>()).is_absolute(),
              "project_root is absolute");
    CHECK_MSG(p.contains("build_dir"), "payload carries build_dir");
    CHECK_MSG(p["build_dir"].get<std::string>().find(".build") !=
                  std::string::npos,
              "build_dir points at the build directory");
    CHECK_EQ(p.value("target_name", std::string()), std::string("thing"));
    // config is the RAW target object, verbatim.
    CHECK_MSG(p.contains("config") && p["config"].is_object(),
              "payload carries the raw target config");
    if (p["config"].is_object()) {
        CHECK_EQ(p["config"].value("type", std::string()), std::string("echo1"));
        CHECK_EQ(p["config"].value("out_dir", std::string()),
                 std::string(".build/gen"));
        CHECK(p["config"].contains("stage"));
        CHECK(p["config"].contains("optimize"));
    }
    // context: os/arch/triplet/optimize_level/depsIncludeDirs/depsLibDirs/env
    CHECK_MSG(p.contains("context") && p["context"].is_object(),
              "payload carries context");
    if (p["context"].is_object()) {
        const auto& c = p["context"];
        CHECK_MSG(c.contains("os") && c["os"].is_string() &&
                      !c["os"].get<std::string>().empty(),
                  "context.os is a non-empty string");
        CHECK_MSG(c.contains("arch") && c["arch"].is_string() &&
                      !c["arch"].get<std::string>().empty(),
                  "context.arch is a non-empty string");
        CHECK(c.contains("triplet"));
        CHECK_EQ(c.value("optimize_level", json(nullptr)), json(2));
        CHECK_MSG(c.contains("depsIncludeDirs") &&
                      c["depsIncludeDirs"].is_array(),
                  "context.depsIncludeDirs is an array");
        CHECK_MSG(c.contains("depsLibDirs") && c["depsLibDirs"].is_array(),
                  "context.depsLibDirs is an array");
        CHECK_MSG(c.contains("env") && c["env"].is_object(),
                  "context.env is an object");
    }
    // Absent manifest-level optimize -> optimize_level is JSON null (honesty,
    // not -1 leaking through the wire).
    const std::string root2 = g_tmp + "/payload-noopt";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo2", k_echo1_response,
                       root2 + "/payload.json");
    write_file(root2 + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo2"], "targets": {
                 "thing": {"type": "echo2"}
               }})JSON");
    write_file(root2 + "/plugin_input.txt", "payload\n");
    const auto r2 = run("cd " + root2 + " && " + g_vcpm + " build");
    CHECK_MSG(r2.code == 0, "the no-optimize build succeeds: " + r2.out);
    const auto p2 = json::parse(read_file(root2 + "/payload.json"), nullptr,
                                false);
    CHECK(p2.is_object());
    if (p2.is_object() && p2.contains("context")) {
        CHECK_MSG(p2["context"].contains("optimize_level"),
                  "optimize_level key is present even when absent");
        CHECK(p2["context"]["optimize_level"].is_null());
    }
}

// V24-R7: the resolved config feeds the plugin payload's env — a config
// entry's declared env var, answered by .vcpmrc, rides the payload
// (context.env). The process env wins where they collide (env always wins);
// the config fills the gaps. Non-interactive: the build NEVER blocks.
static void test_payload_env_carries_resolved_config() {
    stub_on_path();
    unsetenv("MY_SDK"); // hermetic: the shell's env never leaks in
    const std::string root = g_tmp + "/payload-config-env";
    const std::string sink = root + "/payload.json";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-cfgenv", k_echo1_response,
                       sink);
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "std": "c++20", "plugins": ["cfgenv"],
               "config": {
                 "mySdk": {"env": "MY_SDK", "prompt": "My SDK", "type": "path"}
               },
               "targets": {
                 "thing": {"type": "cfgenv", "out_dir": ".build/gen",
                           "stage": "auto", "optimize": true}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    // .vcpmrc answers the config key — the env var stays UNSET. (Plain
    // string: R6 taught us what a raw-string nest does to JSON.)
    write_file(root + "/.vcpmrc", "{\"mySdk\": \"/from/rc\"}");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0,
              "the build with config-fed env succeeds: " + r.out);
    const auto p = json::parse(read_file(sink), nullptr, false);
    CHECK(p.is_object());
    if (!p.is_object()) return;
    CHECK_MSG(p.contains("context") && p["context"].is_object(),
              "payload carries context");
    if (!p["context"].is_object()) return;
    const auto& c = p["context"];
    CHECK_MSG(c.contains("env") && c["env"].is_object(),
              "payload carries context.env");
    if (!c.contains("env") || !c["env"].is_object()) return;
    CHECK_MSG(c["env"].contains("MY_SDK"),
              "the resolved config env var rides the payload");
    if (c["env"].contains("MY_SDK"))
        CHECK_EQ(c["env"]["MY_SDK"].get<std::string>(), std::string("/from/rc"));
}

static void test_response_validation() {
    stub_on_path();
    struct variant {
        const char* name;
        std::string response;
        const char* expect_substring;
    };
    const std::vector<variant> variants = {
        {"malformed", "{\"api_version\": 1,", "JSON"},
        {"no-api-version",
         R"JSON({"rules": [], "edges": [], "exported_outputs": []})JSON",
         "api_version"},
        {"wrong-api-version",
         R"JSON({"api_version": 2, "rules": [], "edges": [], "exported_outputs": []})JSON",
         "api_version"},
        {"unknown-response-field",
         R"JSON({"api_version": 1, "rules": [], "edges": [], "exported_outputs": [], "bogus": 1})JSON",
         "bogus"},
        {"rule-missing-command",
         R"JSON({"api_version": 1, "rules": [{"name": "r"}], "edges": [], "exported_outputs": []})JSON",
         "command"},
        {"edge-unknown-rule",
         R"JSON({"api_version": 1, "rules": [{"name": "r", "command": "true"}],
                 "edges": [{"outputs": [".build/gen/x"], "rule": "ghost"}],
                 "exported_outputs": []})JSON",
         "ghost"},
        {"edge-empty-outputs",
         R"JSON({"api_version": 1, "rules": [{"name": "r", "command": "true"}],
                 "edges": [{"outputs": [], "rule": "r"}],
                 "exported_outputs": []})JSON",
         "outputs"},
        {"vars-nonstring-value",
         R"JSON({"api_version": 1, "rules": [{"name": "r", "command": "true"}],
                 "edges": [{"outputs": [".build/gen/x"], "rule": "r",
                           "vars": {"n": 42}}],
                 "exported_outputs": []})JSON",
         "vars"},
        {"exported-outputs-not-array",
         R"JSON({"api_version": 1, "rules": [], "edges": [], "exported_outputs": ".build/gen/x"})JSON",
         "exported_outputs"},
        {"required-tools-nonstring",
         R"JSON({"api_version": 1, "rules": [], "edges": [], "exported_outputs": [],
                 "required_tools": [42]})JSON",
         "required_tools"},
    };
    for (const auto& v : variants) {
        const std::string root = g_tmp + "/resp-" + v.name;
        make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", v.response);
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                     "thing": {"type": "echo1"}
                   }})JSON");
        write_file(root + "/plugin_input.txt", "payload\n");
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code != 0, std::string("response variant \"") + v.name +
                                   "\" must die");
        CHECK_MSG(r.out.find(v.expect_substring) != std::string::npos,
                  std::string("response variant \"") + v.name +
                      "\" diagnostic mentions \"" + v.expect_substring +
                      "\": " + r.out);
    }
    // Missing required channel keys die; empty arrays are the honest way to
    // contribute nothing.
    const std::vector<std::string> missing_keys = {"rules", "edges",
                                                   "exported_outputs"};
    for (const auto& key : missing_keys) {
        const std::string root = g_tmp + "/resp-missing-" + key;
        json resp = json::parse(k_echo1_response);
        resp.erase(key);
        make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", resp.dump());
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                     "thing": {"type": "echo1"}
                   }})JSON");
        write_file(root + "/plugin_input.txt", "payload\n");
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code != 0, "missing response key \"" + key + "\" must die");
        CHECK_MSG(r.out.find(key) != std::string::npos,
                  "the diagnostic names the missing key: " + r.out);
    }
}

static void test_response_unknown_capability() {
    stub_on_path();
    // system_dependencies entries obey the V6 law even through the plugin
    // channel: the knowledge table is the ONLY home of capability names.
    const std::string root = g_tmp + "/resp-badcap";
    json resp = json::parse(k_echo1_response);
    resp["system_dependencies"] = json::array({"nonsense-capability"});
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", resp.dump());
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code != 0, "an unknown capability in a plugin response dies");
    CHECK_MSG(r.out.find("nonsense-capability") != std::string::npos,
              "the diagnostic names the offender");
}

static void test_plugin_exit_nonzero_provenance() {
    stub_on_path();
    const std::string root = g_tmp + "/plugin-fail";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", "", "", 3,
                       "plugin exploded on purpose");
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code != 0, "a failing plugin fails the build");
    CHECK_MSG(r.out.find("thing") != std::string::npos,
              "the diagnostic names the target");
    CHECK_MSG(r.out.find("echo1") != std::string::npos,
              "the diagnostic names the plugin");
    CHECK_MSG(r.out.find("3") != std::string::npos,
              "the diagnostic carries the exit code");
    CHECK_MSG(r.out.find("plugin exploded on purpose") != std::string::npos,
              "the plugin's stderr rides into the diagnostic");
}

// ---------------------------------------------------------------------------
// lowering: provenance, determinism, the rule namespace
// ---------------------------------------------------------------------------

static void test_lowering_provenance_and_determinism() {
    stub_on_path();
    const std::string root = g_tmp + "/lowering";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", k_echo1_response);
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r1 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r1.code == 0, "the lowering build succeeds: " + r1.out);
    const std::string ninja1 = read_file(root + "/.build/build.ninja");
    // Provenance: generated files explain themselves.
    CHECK_MSG(ninja1.find("echo_rule") != std::string::npos,
              "the plugin's rule is lowered into build.ninja");
    CHECK_MSG(ninja1.find("mkdir -p .build/gen && cp $in $out") !=
                  std::string::npos,
              "the plugin's command rides verbatim");
    CHECK_MSG(ninja1.find("purpose = evidence") != std::string::npos,
              "edge vars are rendered");
    CHECK_MSG(ninja1.find("#") != std::string::npos &&
                  ninja1.find("echo1") != std::string::npos,
              "provenance comments name the plugin");
    // Determinism: same disk state -> byte-identical build.ninja.
    fs::remove(root + "/.build/build.ninja");
    const auto r2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r2.code == 0, "the rebuild succeeds: " + r2.out);
    CHECK_MSG(read_file(root + "/.build/build.ninja") == ninja1,
              "generation is byte-identical across runs");
}

// A target-aware plugin template: __TARGET__ is sed-replaced with the payload's
// target_name, so every target produces ITS OWN outputs. (Two targets claiming
// one output is a collision — ninja itself rejects it — not a dedup case.)
static const char* k_echo1_template = R"JSON({
  "api_version": 1,
  "rules": [{"name": "echo_rule", "command": "mkdir -p .build/gen && cp $in $out",
             "description": "ECHO $out"}],
  "edges": [{"outputs": [".build/gen/__TARGET__.txt"], "rule": "echo_rule",
             "inputs": ["plugin_input.txt"], "vars": {"purpose": "evidence"}}],
  "exported_outputs": [".build/gen/__TARGET__.txt"],
  "required_tools": [],
  "system_dependencies": []
})JSON";

static void make_target_aware_plugin(const std::string& path,
                                     const std::string& template_text) {
    std::string s = "#!/bin/sh\n";
    s += "payload=$(cat)\n";
    s += "tgt=$(printf '%s' \"$payload\" | "
         "sed -n 's/.*\"target_name\":[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n";
    s += "sed \"s/__TARGET__/$tgt/g\" <<'V8_TEMPLATE_EOF'\n";
    s += template_text + "\nV8_TEMPLATE_EOF\n";
    write_exec(path, s);
}

static void test_rule_namespace_laws() {
    stub_on_path();
    // Two targets served by ONE plugin: the identical rule is emitted once,
    // once per target's edge.
    {
        const std::string root = g_tmp + "/rules-dedup";
        make_target_aware_plugin(g_stub_bin + "/vcpm-plugin-echo1",
                                 k_echo1_template);
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                     "one": {"type": "echo1"},
                     "two": {"type": "echo1"}
                   }})JSON");
        write_file(root + "/plugin_input.txt", "payload\n");
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code == 0, "two targets, one plugin: " + r.out);
        const std::string ninja = read_file(root + "/.build/build.ninja");
        CHECK_EQ(count_occurrences(ninja, "rule echo_rule"), 1);
        CHECK_MSG(ninja.find("build .build/gen/one.txt: echo_rule") !=
                      std::string::npos,
                  "target one's edge is lowered");
        CHECK_MSG(ninja.find("build .build/gen/two.txt: echo_rule") !=
                      std::string::npos,
                  "target two's edge is lowered");
        CHECK(file_exists(root + "/.build/gen/one.txt"));
        CHECK(file_exists(root + "/.build/gen/two.txt"));
    }
    // Same rule NAME from two DIFFERENT plugins with different commands: die.
    {
        const std::string root = g_tmp + "/rules-conflict";
        json a = json::parse(k_echo1_response);
        json b = json::parse(k_echo1_response);
        a["rules"][0]["command"] = "true";
        b["rules"][0]["command"] = "false";
        make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", a.dump());
        // The path-form entry resolves repo-relative: the file must live at
        // root/tools/, not on PATH.
        make_script_plugin(root + "/tools/vcpm-plugin-atlas2", b.dump());
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1",
                                                    "./tools/vcpm-plugin-atlas2"],
                   "targets": {
                     "one": {"type": "echo1"},
                     "two": {"type": "atlas2"}
                   }})JSON");
        write_file(root + "/plugin_input.txt", "payload\n");
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code != 0, "conflicting rule definitions must die");
        CHECK_MSG(r.out.find("echo_rule") != std::string::npos,
                  "the diagnostic names the rule");
    }
    // A plugin rule named like a vcpm built-in rule: die.
    {
        const std::string root = g_tmp + "/rules-builtin";
        json a = json::parse(k_echo1_response);
        a["rules"][0]["name"] = "cxx";
        make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", a.dump());
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                     "one": {"type": "echo1"}
                   }})JSON");
        write_file(root + "/plugin_input.txt", "payload\n");
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code != 0, "a plugin rule may not shadow a built-in");
        CHECK_MSG(r.out.find("cxx") != std::string::npos,
                  "the diagnostic names the collision");
    }
    // An invalid rule NAME (whitespace) dies: rule names go into build.ninja
    // syntax verbatim.
    {
        const std::string root = g_tmp + "/rules-badname";
        json a = json::parse(k_echo1_response);
        a["rules"][0]["name"] = "bad name";
        make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", a.dump());
        write_file(root + "/vcpm.json",
                   R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                     "one": {"type": "echo1"}
                   }})JSON");
        write_file(root + "/plugin_input.txt", "payload\n");
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code != 0, "an invalid rule name must die");
    }
}

// ---------------------------------------------------------------------------
// after wiring, collisions, `all`, test selection
// ---------------------------------------------------------------------------

static void test_after_wiring_e2e() {
    stub_on_path();
    // The plugin generates .build/gen/version.h via its rule; the app includes
    // it and runs. `after` is the order-only mechanism that makes the generated
    // header visible BEFORE the cxx edge runs (the V4 law, plugin edition).
    const std::string root = g_tmp + "/after-e2e";
    json resp = json::parse(k_echo1_response);
    resp["rules"][0]["command"] =
        "mkdir -p .build/gen && cp $in $out";
    resp["edges"][0]["outputs"] = json::array({".build/gen/version.h"});
    resp["edges"][0]["inputs"] = json::array({"counter.txt"});
    resp["exported_outputs"] = json::array({".build/gen/version.h"});
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", resp.dump());
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "std": "c++20", "plugins": ["echo1"],
               "targets": {
                 "gen": {"type": "echo1"},
                 "demo": {"type": "app", "src": ["app/main.cpp"],
                          "includeDirs": [".build/gen"],
                          "after": ["gen"]}
               }})JSON");
    write_file(root + "/counter.txt", "#define COUNTER 42\n");
    write_file(root + "/app/main.cpp",
               "#include \"version.h\"\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"counter: %d\\n\", COUNTER); "
               "return 0; }\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "the after-wired build succeeds: " + r.out);
    CHECK_MSG(file_exists(root + "/.build/bin/demo"), "demo exists");
    CHECK_MSG(file_exists(root + "/.build/gen/version.h"),
              "the generated header exists");
    const auto run_r = run(root + "/.build/bin/demo");
    CHECK_MSG(run_r.out.find("counter: 42") != std::string::npos,
              "the app consumed the generated header: " + run_r.out);
    // The order-only edge is in the ninja file, verbatim.
    const std::string ninja = read_file(root + "/.build/build.ninja");
    CHECK_MSG(ninja.find(" || .build/gen/version.h") != std::string::npos,
              "the app's edges order-only the plugin output");
}

static void test_collision_with_app_binary_is_diagnosed() {
    stub_on_path();
    // A plugin exporting .build/bin/demo collides with the app named demo:
    // the V7 collision law sees plugin outputs exactly like compiled targets.
    const std::string root = g_tmp + "/collision";
    json resp = json::parse(k_echo1_response);
    resp["exported_outputs"] = json::array({".build/bin/demo"});
    resp["edges"][0]["outputs"] = json::array({".build/bin/demo"});
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", resp.dump());
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "gen": {"type": "echo1"},
                 "demo": {"type": "app", "src": ["app/main.cpp"]}
               }})JSON");
    write_file(root + "/app/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code != 0, "the collision must be diagnosed, not ninja-mangled");
    CHECK_MSG(r.out.find("claimed more than once") != std::string::npos,
              "the V7 collision law applies to plugin outputs: " + r.out);
}

static void test_all_phony_and_test_selection() {
    stub_on_path();
    const std::string root = g_tmp + "/all-phony";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", k_echo1_response);
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "build succeeds: " + r.out);
    const std::string ninja = read_file(root + "/.build/build.ninja");
    // The plugin output joins `all` (target_outputs is the membership source).
    CHECK_MSG(ninja.find("build all: phony .build/gen/thing.txt") !=
                  std::string::npos,
              "plugin outputs join the all phony: " + ninja);
    // Plugin outputs are NOT test binaries: `vcpm test <pattern>` never
    // selects them (selection is manifest-driven: test_outputs only).
    const auto t = run("cd " + root + " && " + g_vcpm + " test thing");
    CHECK_MSG(t.code != 0, "plugin outputs are not test binaries");
    CHECK_MSG(t.out.find("no test binaries match") != std::string::npos,
              "the diagnostic says so honestly");
}

// ---------------------------------------------------------------------------
// required_tools, regeneration
// ---------------------------------------------------------------------------

static void test_required_tools_probe() {
    stub_on_path();
    const std::string root = g_tmp + "/reqtools";
    json resp = json::parse(k_echo1_response);
    resp["required_tools"] = json::array({"v8-definitely-not-a-tool"});
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", resp.dump());
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    const auto r1 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r1.code != 0, "a missing required tool must fail before ninja");
    CHECK_MSG(r1.out.find("v8-definitely-not-a-tool") != std::string::npos,
              "the diagnostic names the tool");
    CHECK_MSG(r1.out.find("echo1") != std::string::npos,
              "the diagnostic names the plugin that demands it");
    // The tool present on PATH: proceeds.
    stub_on_path();
    write_exec(g_stub_bin + "/v8-definitely-not-a-tool", "#!/bin/sh\nexit 0\n");
    const auto r2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r2.code == 0, "the satisfied required tool lets the build ride: " +
                                 r2.out);
}

static void test_regeneration_plugin_reruns_per_build() {
    stub_on_path();
    // N `vcpm build` invocations -> N plugin calls. The plugin logs every
    // invocation; editing the plugin changes the next build.ninja. No caching,
    // no staleness — the re-glob/re-invoke is the feature (V7 philosophy,
    // plugin edition).
    const std::string root = g_tmp + "/regeneration";
    const std::string log = root + "/invocations.log";
    {
        std::string s = "#!/bin/sh\n";
        s += "cat > /dev/null\n";
        s += "echo call >> \"" + log + "\"\n";
        s += "cat <<'EOF'\n";
        s += std::string(k_echo1_response);
        s += "\nEOF\n";
        write_exec(g_stub_bin + "/vcpm-plugin-echo1", s);
    }
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "plugins": ["echo1"], "targets": {
                 "thing": {"type": "echo1"}
               }})JSON");
    write_file(root + "/plugin_input.txt", "payload\n");
    for (int i = 0; i < 3; ++i) {
        const auto r = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_MSG(r.code == 0, "build " + std::to_string(i) + " succeeds: " +
                                   r.out);
    }
    // One read, one string: the iterator range must not span two temporaries
    // (that is UB, and it lied about the count during RED development).
    const std::string log_text = read_file(log);
    CHECK_EQ((int)std::count(log_text.begin(), log_text.end(), '\n'), 3);
    // Editing the plugin changes the next generation. The rename must stay
    // self-consistent: an edge may only reference a rule the same response
    // declares (the closed-protocol law), so the edge rides along.
    json resp = json::parse(k_echo1_response);
    resp["rules"][0]["name"] = "echo_rule_renamed";
    resp["edges"][0]["rule"] = "echo_rule_renamed";
    make_script_plugin(g_stub_bin + "/vcpm-plugin-echo1", resp.dump());
    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "the post-edit build succeeds: " + r.out);
    CHECK_MSG(read_file(root + "/.build/build.ninja").find("echo_rule_renamed") !=
                  std::string::npos,
              "the edited plugin's rule name lands in the next build.ninja");
    CHECK_MSG(read_file(root + "/.build/build.ninja").find("rule echo_rule\n") ==
                  std::string::npos,
              "the old rule name is gone");
}

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_v8_plugins");
    g_stub_bin = g_tmp + "/stubbin";
    fs::create_directories(g_stub_bin);
    const char* p = getenv("PATH");
    g_orig_path = p ? p : "";
    // R5 containment: hermetic probe-cache home (never the real ~/.vcpm).
    setenv("VCPM_CACHE_HOME", (g_tmp + "/cache").c_str(), 1);

    test_schema_plugins_shapes();
    test_schema_duplicate_plugin_names();
    test_schema_plugin_type_binding();
    test_schema_plugin_target_open_config();
    test_validate_remains_schema_only();
    test_bare_plugin_resolution();
    test_path_plugin_resolution();
    test_stdin_payload_shape();
    test_payload_env_carries_resolved_config();
    test_response_validation();
    test_response_unknown_capability();
    test_plugin_exit_nonzero_provenance();
    test_lowering_provenance_and_determinism();
    test_rule_namespace_laws();
    test_after_wiring_e2e();
    test_collision_with_app_binary_is_diagnosed();
    test_all_phony_and_test_selection();
    test_required_tools_probe();
    test_regeneration_plugin_reruns_per_build();
    return harness::summary("test_v8_plugins");
}