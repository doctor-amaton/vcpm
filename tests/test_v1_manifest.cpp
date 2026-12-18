// tests/test_v1_manifest.cpp — the V1 contract: TOTAL JSON frontend + schema.
//
// The laws pinned here (AGENTS.md "Inherited invariants", MILESTONES.md V1):
//
//   1. TOTALITY — parsing never throws. Every input yields a consistent
//      result: ok <=> no errors. Diagnostics carry file:line:col.
//   2. SCHEMA — vcpm.json is a CLOSED schema: unknown fields die at parse
//      time with precise diagnostics, not at build time with a ninja mystery.
//      Target types are exactly app|test|custom (Commander's ruling:
//      "leave it generic" — zero special cases, zero product knowledge).
//      Validation RECOVERS: independent violations all get reported.
//   3. CLI — `vcpm validate` exits nonzero on a bad manifest, zero on a good
//      one; `--help` exits zero; the diagnostic format is file:line:col: error:.
//
// In tests, magic numbers are evidence. Every literal below is a claim.
// Where a claim is deliberately loose (consistency-only probes), the comment
// says why: that is nlohmann's documented leniency, not our contract.

#include "vcpm/json.hpp"
#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// globals & helpers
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
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v1-XXXXXX";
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

static bool message_contains(const std::vector<vcpm::json::error>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.message.find(needle) != std::string::npos) return true;
    return false;
}

static bool any_error_on_line(const std::vector<vcpm::json::error>& errs,
                              size_t line) {
    for (const auto& e : errs)
        if (e.line == line) return true;
    return false;
}

// ---------------------------------------------------------------------------
// fixtures (exact line layout is load-bearing: line-pinned claims below)
// ---------------------------------------------------------------------------

static const char* k_valid = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "warnings": true,
  "optimize": 3,
  "deps": { "sdl3": "*" },
  "targets": {
    "core": { "type": "lib", "linkage": "static", "publicIncludeDirs": ["include"] },
    "demo": { "type": "app", "includeDirs": ["src"] },
    "unit": { "type": "test" },
    "shader": { "type": "custom", "cmd": "true", "outputs": [".build/shader.stamp"] }
  },
  "scripts": { "start": "./build/demo" }
})JSON";

// The closed-schema law, pinned with a field unknown at every rung of the
// ladder: "versions" (the misspelling that never enters the schema, forever;
// "version" itself graduated to a KNOWN top-level field at V15-R2 — the
// pkgconf 3.x Version:-law demanded it — and the law's evidence moved to
// this stand-in, which still dies at parse, naming itself).
static const char* k_unknown_top = R"JSON({
  "versions": "x",
  "name": "fixture"
})JSON";

// V1's target schema was deliberately minimal; V2 grows src/deps/linkage via
// failing tests (the ladder works). This fixture pins the CLOSED-schema law
// with a field that is unknown at every rung: "sources" (the misspelling that
// is not in the schema, forever).
static const char* k_unknown_target_field = R"JSON({
  "name": "fixture",
  "targets": { "demo": { "type": "app", "sources": "x.cpp" } }
})JSON";

static const char* k_bad_type = R"JSON({
  "name": "fixture",
  "targets": { "demo": { "type": "service" } }
})JSON";

static const char* k_missing_type = R"JSON({
  "name": "fixture",
  "targets": { "demo": {} }
})JSON";

static const char* k_type_not_string = R"JSON({
  "name": "fixture",
  "targets": { "demo": { "type": 42 } }
})JSON";

static const char* k_script_not_string = R"JSON({
  "name": "fixture",
  "scripts": { "start": 42 }
})JSON";

static const char* k_scripts_not_object = R"JSON({
  "name": "fixture",
  "scripts": []
})JSON";

static const char* k_deps_not_object = R"JSON({
  "name": "fixture",
  "deps": []
})JSON";

static const char* k_deps_value_not_string = R"JSON({
  "name": "fixture",
  "deps": { "sdl3": 1 }
})JSON";

static const char* k_missing_name = R"JSON({
  "targets": {}
})JSON";

static const char* k_name_not_string = R"JSON({
  "name": 42
})JSON";

// Three independent violations, one per line 2/3/4 — the RECOVERY contract:
// a total validator reports all of them, not bail-at-first.
static const char* k_recovery = R"JSON({
  "versions": "x",
  "targets": { "demo": { "type": "service" } },
  "scripts": { "start": 42 },
  "name": "fixture"
})JSON";

// Syntax error deliberately placed on line 2.
static const char* k_syntax_bad = R"JSON({
  "name": ,
})JSON";

// Semantic compiler options: V1 pins their TYPES (string/bool/int); the value
// domains (which std strings, which linkage words) are V2's failing test to
// demand, because that's where they become flags.
static const char* k_std_not_string = R"JSON({
  "name": "fixture",
  "std": 42
})JSON";

static const char* k_warnings_not_bool = R"JSON({
  "name": "fixture",
  "warnings": "yes"
})JSON";

static const char* k_optimize_not_int = R"JSON({
  "name": "fixture",
  "optimize": "3"
})JSON";

// Library visibility fields: V1 pins types (array-of-string / string).
// The camelCase law (Commander's ruling, 2026-12-13): multi-word JSON entries
// are camelCase — the snake_case spellings are unknown fields now (clean
// break, closed schema; the field list in the diagnostic is the hint).
static const char* k_include_dirs_not_array = R"JSON({
  "name": "fixture",
  "targets": { "demo": { "type": "app", "includeDirs": "src" } }
})JSON";

static const char* k_public_dirs_bad_element = R"JSON({
  "name": "fixture",
  "targets": { "core": { "type": "lib", "publicIncludeDirs": [1] } }
})JSON";

static const char* k_snake_case_include_spellings = R"JSON({
  "name": "fixture",
  "targets": { "demo": { "type": "app", "include_dirs": ["src"], "public_include_dirs": ["include"] } }
})JSON";

static const char* k_linkage_not_string = R"JSON({
  "name": "fixture",
  "targets": { "core": { "type": "lib", "linkage": 42 } }
})JSON";

// ---------------------------------------------------------------------------
// 1. TOTALITY: the parser never throws, ever
// ---------------------------------------------------------------------------

static void test_parse_valid_documents() {
    // Valid JSON of every shape must parse clean: no errors, ok set.
    const std::vector<std::string> valid = {
        "{}", "[]", "null", "true", "false", "123", "-4.5e+2", "\"s\"",
        "  { \"a\": [1, 2, {\"b\": null}] }  ",
        "{\"a\":{\"b\":{\"c\":[true,false,null]}}}",
    };
    for (const auto& text : valid) {
        auto r = vcpm::json::parse(text, "probe.json");
        CHECK_MSG(r.ok, "expected parse ok for: " + text);
        CHECK_MSG(r.errors.empty(), "expected no errors for: " + text);
    }
}

static void test_parse_total_never_throws() {
    // expect: 1 = must parse ok, 0 = must fail, -1 = consistency only
    // (leniency varies by input class; our contract is totality, not nlohmann's
    // RFC strictness — those probes assert consistency and nothing more).
    struct probe {
        std::string text;
        int expect;
        const char* why;
    };
    const std::vector<probe> probes = {
        {"", 0, "empty input is not a JSON text"},
        {"{", 0, "truncated object"},
        {"{\"a\":", 0, "truncated after colon"},
        {"[1,", 0, "truncated after comma"},
        {"{\"a\":1,}", 0, "trailing comma is not RFC 8259"},
        {"\"unterminated", 0, "unterminated string"},
        {"{,}", 0, "comma where a key belongs"},
        {"1 2", 0, "trailing content after a complete value"},
        {"[[[[[[[[", 0, "unclosed arrays"},
        {"   \t\r\n  ", 0, "whitespace only: no value"},
        {"\"\\q\"", 0, "invalid escape sequence"},
        {"{\"a\": \"b\x01c\"}", -1, "raw control char in string: leniency varies"},
        {"{\"a\": \"\xff\xfe\"}", -1, "invalid UTF-8: leniency varies"},
        {"1e999", -1, "double overflow: behavior varies"},
        {"{\"a\": 01}", -1, "leading zero: leniency varies"},
    };
    for (const probe& p : probes) {
        bool threw = false;
        vcpm::json::result r;
        try {
            r = vcpm::json::parse(p.text, "probe.json");
        } catch (...) {
            threw = true;
        }
        CHECK_MSG(!threw, std::string("THE TOTAL PARSER THREW on: ") + p.why);
        if (threw) continue;
        // The consistency law: ok <=> no errors. Always.
        CHECK_MSG(r.ok == r.errors.empty(),
                  std::string("ok/errors inconsistent on: ") + p.why);
        if (!r.ok) {
            CHECK(!r.errors.empty());
            CHECK(!r.errors[0].message.empty());
            CHECK(r.errors[0].line >= 1);
            CHECK(r.errors[0].col >= 1);
        }
        if (p.expect == 0) CHECK_MSG(!r.ok, std::string("expected parse failure: ") + p.why);
        if (p.expect == 1) CHECK_MSG(r.ok, std::string("expected parse ok: ") + p.why);
    }
}

static void test_parse_syntax_error_positions() {
    // The syntax error sits on line 2; the contract says line 2.
    auto r = vcpm::json::parse(k_syntax_bad, "syn.json");
    CHECK(!r.ok);
    CHECK_EQ(r.errors.size(), 1u);
    CHECK_EQ(r.errors[0].line, 2u);
    CHECK(r.errors[0].col >= 1);
    CHECK(!r.errors[0].message.empty());
}

static void test_parse_deep_nesting_survives() {
    // 10k-deep array: the parser must not die (stack, memory, or otherwise).
    // If this segfaults, the ledger records the depth ceiling and the wrapper
    // grows a guard. Evidence first.
    const size_t depth = 10000;
    std::string deep(depth, '[');
    deep += std::string(depth, ']');
    bool threw = false;
    try {
        auto r = vcpm::json::parse(deep, "deep.json");
        CHECK_MSG(r.ok == r.errors.empty(), "deep nesting consistency");
        if (r.ok) CHECK(r.value.is_array());
    } catch (...) {
        threw = true;
    }
    CHECK_MSG(!threw, "the total parser threw on deep nesting");
}

// ---------------------------------------------------------------------------
// 2. SCHEMA: closed schema, precise diagnostics, recovery
// ---------------------------------------------------------------------------

static void test_schema_accepts_valid_manifest() {
    auto vr = vcpm::manifest::validate(k_valid, "vcpm.json");
    CHECK_MSG(vr.ok, "valid manifest must validate");
    CHECK_MSG(vr.errors.empty(), "no errors on a valid manifest");
    CHECK_EQ(vr.manifest.name, std::string("fixture"));
    // targets sorted by name (nlohmann objects are ordered maps; the V2 emitter
    // depends on deterministic order)
    CHECK_EQ(vr.manifest.targets.size(), 4u);
    if (vr.manifest.targets.size() == 4) {
        CHECK_EQ(vr.manifest.targets[0].name, std::string("core"));
        CHECK_EQ(vr.manifest.targets[0].type, std::string("lib"));
        CHECK_EQ(vr.manifest.targets[1].name, std::string("demo"));
        CHECK_EQ(vr.manifest.targets[1].type, std::string("app"));
        CHECK_EQ(vr.manifest.targets[2].name, std::string("shader"));
        CHECK_EQ(vr.manifest.targets[2].type, std::string("custom"));
        CHECK_EQ(vr.manifest.targets[3].name, std::string("unit"));
        CHECK_EQ(vr.manifest.targets[3].type, std::string("test"));
    }
    CHECK_EQ(vr.manifest.scripts.count("start"), 1u);
    CHECK_EQ(vr.manifest.scripts.at("start"), std::string("./build/demo"));
    CHECK_EQ(vr.manifest.deps.count("sdl3"), 1u);
    CHECK_EQ(vr.manifest.deps.at("sdl3").spec, std::string("*"));
}

static void test_schema_rejects_unknown_top_level() {
    auto vr = vcpm::manifest::validate(k_unknown_top, "vcpm.json");
    CHECK(!vr.ok);
    CHECK(!vr.errors.empty());
    CHECK_MSG(message_contains(vr.errors, "version"),
              "unknown-field diagnostic must name the field");
    CHECK_MSG(any_error_on_line(vr.errors, 2),
              "diagnostic must point at the offending line");
}

static void test_schema_rejects_unknown_target_field() {
    auto vr = vcpm::manifest::validate(k_unknown_target_field, "vcpm.json");
    CHECK(!vr.ok);
    CHECK_MSG(message_contains(vr.errors, "src"),
              "unknown target field must be named in the diagnostic");
}

static void test_schema_rejects_bad_target_type() {
    auto vr = vcpm::manifest::validate(k_bad_type, "vcpm.json");
    CHECK(!vr.ok);
    // The diagnostic must teach the enum: app|lib|test|custom, nothing else.
    CHECK_MSG(message_contains(vr.errors, "app"), "enum diagnostic lists app");
    CHECK_MSG(message_contains(vr.errors, "lib"), "enum diagnostic lists lib");
    CHECK_MSG(message_contains(vr.errors, "test"), "enum diagnostic lists test");
    CHECK_MSG(message_contains(vr.errors, "custom"), "enum diagnostic lists custom");
}

static void test_schema_rejects_missing_or_nonstring_type() {
    auto missing = vcpm::manifest::validate(k_missing_type, "vcpm.json");
    CHECK(!missing.ok);
    CHECK_MSG(message_contains(missing.errors, "type"),
              "missing type must be diagnosed");
    auto nonstring = vcpm::manifest::validate(k_type_not_string, "vcpm.json");
    CHECK(!nonstring.ok);
}

static void test_schema_rejects_bad_scripts() {
    auto not_string = vcpm::manifest::validate(k_script_not_string, "vcpm.json");
    CHECK(!not_string.ok);
    auto not_object = vcpm::manifest::validate(k_scripts_not_object, "vcpm.json");
    CHECK(!not_object.ok);
}

static void test_schema_rejects_bad_deps() {
    auto not_object = vcpm::manifest::validate(k_deps_not_object, "vcpm.json");
    CHECK(!not_object.ok);
    auto value_not_string = vcpm::manifest::validate(k_deps_value_not_string, "vcpm.json");
    CHECK(!value_not_string.ok);
}

static void test_schema_rejects_bad_name() {
    auto missing = vcpm::manifest::validate(k_missing_name, "vcpm.json");
    CHECK(!missing.ok);
    CHECK_MSG(message_contains(missing.errors, "name"),
              "missing name must be diagnosed");
    auto nonstring = vcpm::manifest::validate(k_name_not_string, "vcpm.json");
    CHECK(!nonstring.ok);
}

static void test_schema_recovery_reports_every_violation() {
    // Three independent violations on lines 2/3/4 — recovery, not bail-at-first.
    auto vr = vcpm::manifest::validate(k_recovery, "vcpm.json");
    CHECK(!vr.ok);
    CHECK_EQ(vr.errors.size(), 3u);
    std::vector<size_t> lines;
    for (const auto& e : vr.errors) lines.push_back(e.line);
    std::sort(lines.begin(), lines.end());
    CHECK_EQ(lines, (std::vector<size_t>{2, 3, 4}));
}

static void test_schema_semantic_option_types() {
    CHECK_MSG(!vcpm::manifest::validate(k_std_not_string, "vcpm.json").ok,
              "std must be a string");
    CHECK_MSG(!vcpm::manifest::validate(k_warnings_not_bool, "vcpm.json").ok,
              "warnings must be a bool");
    CHECK_MSG(!vcpm::manifest::validate(k_optimize_not_int, "vcpm.json").ok,
              "optimize must be an int");
}

static void test_schema_visibility_field_types() {
    CHECK_MSG(!vcpm::manifest::validate(k_include_dirs_not_array, "vcpm.json").ok,
              "includeDirs must be an array");
    CHECK_MSG(!vcpm::manifest::validate(k_public_dirs_bad_element, "vcpm.json").ok,
              "publicIncludeDirs elements must be strings");
    CHECK_MSG(!vcpm::manifest::validate(k_linkage_not_string, "vcpm.json").ok,
              "linkage must be a string");
}

// The camelCase law, enforced: the snake_case spellings of the library-visibility
// fields are unknown fields now. Clean break — the old names die at parse time,
// and the diagnostic's field list teaches the new ones.
static void test_schema_snake_case_include_spellings_are_dead() {
    auto vr = vcpm::manifest::validate(k_snake_case_include_spellings,
                                       "vcpm.json");
    CHECK(!vr.ok);
    bool saw_include = false, saw_public = false, saw_camel_list = false;
    for (const auto& e : vr.errors) {
        if (e.message.find("\"include_dirs\"") != std::string::npos)
            saw_include = true;
        if (e.message.find("\"public_include_dirs\"") != std::string::npos)
            saw_public = true;
        if (e.message.find("includeDirs") != std::string::npos &&
            e.message.find("publicIncludeDirs") != std::string::npos)
            saw_camel_list = true;
    }
    CHECK_MSG(saw_include, "include_dirs must die as an unknown field");
    CHECK_MSG(saw_public, "public_include_dirs must die as an unknown field");
    CHECK_MSG(saw_camel_list,
              "the diagnostic's target-field list must teach the camelCase names");
}

static void test_schema_syntax_errors_pass_through() {
    auto vr = vcpm::manifest::validate("not json", "vcpm.json");
    CHECK(!vr.ok);
    CHECK(!vr.errors.empty());
    auto empty = vcpm::manifest::validate("", "vcpm.json");
    CHECK(!empty.ok);
}

// ---------------------------------------------------------------------------
// 3. CLI: the exit-code contract
// ---------------------------------------------------------------------------

static void test_cli_help() {
    auto r = run(g_vcpm + " --help");
    CHECK_EQ(r.code, 0);
    CHECK_MSG(r.out.find("validate") != std::string::npos,
              "help must document the validate verb");
}

static void test_cli_validate_good() {
    write_file(g_tmp + "/good.json", k_valid);
    auto r = run(g_vcpm + " validate " + g_tmp + "/good.json");
    CHECK_MSG(r.code == 0, "validate of a good manifest must exit 0, got " +
                               std::to_string(r.code) + ": " + r.out);
}

static void test_cli_validate_syntax_bad() {
    write_file(g_tmp + "/bad.json", k_syntax_bad);
    auto r = run(g_vcpm + " validate " + g_tmp + "/bad.json");
    CHECK_MSG(r.code != 0, "validate of a syntax-bad manifest must exit nonzero");
    // The format law: file:line:col: error: — line 2 is where the error lives.
    CHECK_MSG(r.out.find("bad.json:2:") != std::string::npos,
              "diagnostic must be file:line:col shaped, got: " + r.out);
    CHECK_MSG(r.out.find("error:") != std::string::npos,
              "diagnostic must carry the error: marker");
}

static void test_cli_validate_schema_bad_recovers() {
    write_file(g_tmp + "/schema.json", k_recovery);
    auto r = run(g_vcpm + " validate " + g_tmp + "/schema.json");
    CHECK_MSG(r.code != 0, "validate of a schema-bad manifest must exit nonzero");
    CHECK_MSG(count_occurrences(r.out, "error:") == 3,
              "all three violations must be reported, got: " + r.out);
}

static void test_cli_validate_missing_file() {
    auto r = run(g_vcpm + " validate " + g_tmp + "/nosuch.json");
    CHECK_MSG(r.code != 0, "validate of a missing file must exit nonzero");
    CHECK_MSG(r.out.find("nosuch.json") != std::string::npos,
              "diagnostic must name the missing file");
}

static void test_cli_usage_errors() {
    auto noargs = run(g_vcpm);
    CHECK_MSG(noargs.code != 0, "bare invocation must exit nonzero");
    auto unknown = run(g_vcpm + " frobnicate");
    CHECK_MSG(unknown.code != 0, "unknown verb must exit nonzero");
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) g_vcpm = argv[1];
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_v1_manifest");

    test_parse_valid_documents();
    test_parse_total_never_throws();
    test_parse_syntax_error_positions();
    test_parse_deep_nesting_survives();

    test_schema_accepts_valid_manifest();
    test_schema_rejects_unknown_top_level();
    test_schema_rejects_unknown_target_field();
    test_schema_rejects_bad_target_type();
    test_schema_rejects_missing_or_nonstring_type();
    test_schema_rejects_bad_scripts();
    test_schema_rejects_bad_deps();
    test_schema_rejects_bad_name();
    test_schema_recovery_reports_every_violation();
    test_schema_semantic_option_types();
    test_schema_visibility_field_types();
    test_schema_snake_case_include_spellings_are_dead();
    test_schema_syntax_errors_pass_through();

    test_cli_help();
    test_cli_validate_good();
    test_cli_validate_syntax_bad();
    test_cli_validate_schema_bad_recovers();
    test_cli_validate_missing_file();
    test_cli_usage_errors();

    std::filesystem::remove_all(g_tmp);
    return harness::summary("test_v1_manifest");
}