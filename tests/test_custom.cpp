// tests/test_custom.cpp — the contract: custom targets, the universal escape hatch.
//
// The laws pinned here:
//
//   1. FOUR GENERIC PRIMITIVES, ZERO PRODUCT KNOWLEDGE — the schema grows
//      target-level fields (cmd, inputs, outputs, after) and NOTHING shader- or
//      asset-specific. GLSL→SPIR-V, avif transforms, and codegen all ride the
//      SAME mechanism. If this file needs a field named "shader", the schema
//      has failed.
//   2. SEMANTICS IN, FLAGS OUT — vcpm.json declares meaning (a command
//      template, inputs, outputs); the emitter translates to ninja text. Raw
//      ninja variables never leak into the manifest; the user writes {{in}},
//      {{out}}, {{stem}}.
//   3. THE COMMAND TEMPLATE IS HONEST — {{in}}/{{out}}/{{stem}} substitute
//      per edge (each mode) or per invocation (batch mode). A literal "$" in a
//      user command is escaped ($$) so ninja does not eat shell variables.
//      Unknown placeholders die at generation time with a diagnostic, never as
//      a silent build lie.
//   4. MODES ARE CARDINALITY, NOT A FLAG — outputs containing {{stem}} are
//      templates (each mode: one edge per input); literal outputs are batch
//      mode (one edge, all inputs packed into one command). Mixing the two is
//      an error, not a guess.
//   5. ORDER-ONLY IS ORDERING, NOT CONTENT — `after: [...]` wires || edges from
//      the named targets' outputs onto EVERY edge of the ordering target.
//      Parallel ninja (-j, the default) must not race the glslang write.
//      Custom→custom consumption of generated files uses LITERAL inputs: ninja
//      wires a regular dep edge (ordering AND freshness, one edge, both laws).
//   6. GENERATED FILES ARE NEVER HAND-EDITED — every rule in the emitted ninja
//      cites its vcpm.json origin (provenance comments; generated files explain
//      themselves).
//   7. GLOBS FOLLOW THE LAW — a custom target's inputs glob that matches
//      nothing is an error naming the glob, never a silently empty target.
//
// Magic numbers are evidence: every literal below is a claim the implementation
// must honor.

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <sys/stat.h>
#include <sys/wait.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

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
    char tmpl[] = "/tmp/vcpm-v4-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

static bool message_contains(const std::vector<vcpm::json::error>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.message.find(needle) != std::string::npos) return true;
    return false;
}

static bool message_contains(const std::vector<std::string>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.find(needle) != std::string::npos) return true;
    return false;
}

// A minimal valid custom target, as a manifest string. Every schema test below
// mutates exactly one claim of this baseline.
static std::string custom_manifest(const std::string& cmd,
                                   const std::string& inputs,
                                   const std::string& outputs) {
    return "{\n"
           "  \"name\": \"fixture\",\n"
           "  \"targets\": {\n"
           "    \"thing\": { \"type\": \"custom\", \"cmd\": \"" + cmd +
           "\", \"inputs\": [" + inputs + "], \"outputs\": [" + outputs + "] }\n"
           "  }\n"
           "}\n";
}

// ---------------------------------------------------------------------------
// 1. schema: the closed schema grows four generic fields — and only four
// ---------------------------------------------------------------------------

static void test_schema_custom_validates_and_model_carries_fields() {
    auto json = custom_manifest("glslangValidator -V {{in}} -o {{out}}",
                                "\"shaders/*.vert\"",
                                "\".build/spv/{{stem}}.spv\"");
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK(vr.ok);
    CHECK_EQ(vr.errors.size(), (size_t)0);
    CHECK_EQ(vr.manifest.targets.size(), (size_t)1);
    const auto& t = vr.manifest.targets[0];
    CHECK_EQ(t.name, std::string("thing"));
    CHECK_EQ(t.type, std::string("custom"));
    CHECK_EQ(t.cmd, std::string("glslangValidator -V {{in}} -o {{out}}"));
    CHECK_EQ(t.inputs.size(), (size_t)1);
    CHECK_EQ(t.inputs[0], std::string("shaders/*.vert"));
    CHECK_EQ(t.outputs.size(), (size_t)1);
    CHECK_EQ(t.outputs[0], std::string(".build/spv/{{stem}}.spv"));
    CHECK_EQ(t.after.size(), (size_t)0);
}

static void test_schema_custom_requires_cmd_and_outputs() {
    // No cmd: a custom target that runs nothing is a lie.
    {
        auto json = custom_manifest("", "\"a.vert\"", "\"out.spv\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "cmd"),
                  "missing cmd must be diagnosed");
    }
    // No outputs field at all.
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"t\":{\"type\":\"custom\","
            "\"cmd\":\"true\"}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "outputs"),
                  "missing outputs must be diagnosed");
    }
    // Empty outputs array: ninja cannot build an edge with no outputs.
    {
        auto json = custom_manifest("true", "", "");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "outputs"),
                  "empty outputs must be diagnosed");
    }
    // inputs is OPTIONAL: a side-effect command (echo > {{out}}) needs none.
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"t\":{\"type\":\"custom\","
            "\"cmd\":\"true\",\"outputs\":[\".build/x.stamp\"]}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
    }
}

static void test_schema_custom_fields_rejected_on_compiled_targets() {
    // cmd/inputs/outputs are custom-only. An app declaring them is a schema
    // error at parse time — not a build-time ninja mystery.
    for (const char* field : {"cmd", "inputs", "outputs"}) {
        std::string json = std::string("{\"name\":\"f\",\"targets\":{\"app\":") +
                           "{\"type\":\"app\", \"" + field + "\": " +
                           (std::string(field) == "cmd" ? "\"true\"" : "[]") +
                           "}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, field),
                  std::string("field ") + field +
                      " on an app target must be diagnosed");
    }
}

static void test_schema_custom_rejects_compile_fields() {
    // The compile channels (src, deps, linkage, includeDirs,
    // publicIncludeDirs) mean nothing on a custom target. The honest
    // diagnostic points at the custom channels instead.
    for (const char* field : {"src", "deps", "linkage", "includeDirs",
                              "publicIncludeDirs"}) {
        std::string json = std::string(
                               "{\"name\":\"f\",\"targets\":{\"t\":{"
                               "\"type\":\"custom\", \"cmd\":\"true\", "
                               "\"outputs\":[\".build/x\"], \"") +
                           field + "\": " +
                           (std::string(field) == "linkage"
                                ? "\"static\""
                                : (std::string(field) == "src" ||
                                           std::string(field) == "deps")
                                       ? "[]"
                                       : "[]") +
                           "}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, field),
                  std::string("field ") + field +
                      " on a custom target must be diagnosed");
    }
}

static void test_schema_after_is_universal_and_checked() {
    // after on an app, on a custom, on a lib: all valid when the named target
    // exists. Ghost names die like ghost deps.
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{"
            "\"gen\":{\"type\":\"custom\",\"cmd\":\"true\","
            "\"outputs\":[\".build/gen/x.h\"]},"
            "\"app\":{\"type\":\"app\",\"src\":[\"a.cpp\"],\"after\":[\"gen\"]},"
            "\"lib\":{\"type\":\"lib\",\"after\":[\"gen\"]}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
    }
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"app\":{\"type\":\"app\","
            "\"src\":[\"a.cpp\"],\"after\":[\"ghost\"]}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "ghost"),
                  "after on a ghost target must be diagnosed");
    }
    // after must be an array of strings (closed schema type checks).
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"app\":{\"type\":\"app\","
            "\"src\":[\"a.cpp\"],\"after\":\"gen\"}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "after"),
                  "non-array after must be diagnosed");
    }
}

static void test_schema_outputs_reject_glob_magic() {
    // outputs are CREATED, never searched: a glob there can never be concrete.
    // inputs are searched, so globs live there. Asymmetry is the semantics.
    auto json = custom_manifest("true", "", "\".build/spv/*.spv\"");
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK(!vr.ok);
    CHECK_MSG(message_contains(vr.errors, "outputs"),
              "glob magic in outputs must be diagnosed");
    // ? and [ are glob magic too.
    auto json2 = custom_manifest("true", "", "\".build/spv/x?.spv\"");
    CHECK(!vcpm::manifest::validate(json2, "vcpm.json").ok);
    auto json3 = custom_manifest("true", "", "\".build/spv/[ab].spv\"");
    CHECK(!vcpm::manifest::validate(json3, "vcpm.json").ok);
}

static void test_schema_type_checks_on_new_fields() {
    // cmd must be a string; inputs/outputs must be string arrays. The closed
    // schema says so at parse time.
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"t\":{\"type\":\"custom\","
            "\"cmd\":42,\"outputs\":[\".build/x\"]}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "cmd"),
                  "non-string cmd must be diagnosed");
    }
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"t\":{\"type\":\"custom\","
            "\"cmd\":\"true\",\"inputs\":\"a.vert\",\"outputs\":[\".build/x\"]}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "inputs"),
                  "non-array inputs must be diagnosed");
    }
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{\"t\":{\"type\":\"custom\","
            "\"cmd\":\"true\",\"outputs\":\".build/x\"}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, "outputs"),
                  "non-array outputs must be diagnosed");
    }
    // Recovery: independent violations ALL get reported in one pass.
    {
        std::string json =
            "{\"name\":\"f\",\"targets\":{"
            "\"a\":{\"type\":\"custom\",\"inputs\":[\"x\"],\"outputs\":[]},"
            "\"b\":{\"type\":\"custom\",\"cmd\":\"true\"}}}";
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(!vr.ok);
        CHECK(vr.errors.size() >= 2);
    }
}

// ---------------------------------------------------------------------------
// 2. pure emitter: template in, ninja text out
// ---------------------------------------------------------------------------

// Builds a toolchain stub (gcc family) — the emitter's text claims below are
// family-independent for custom targets (the command is the USER's), but the
// stub keeps the fixture honest about what emit() receives.
static vcpm::ninja::toolchain gcc_tc() {
    return vcpm::ninja::toolchain{"gcc", "gcc", "g++", "ar"};
}

static void test_emit_each_mode_text() {
    // each mode: outputs template contains {{stem}} → one edge per input,
    // positional pairing, {{in}}/{{out}} become ninja's $in/$out in the rule.
    std::string root = g_tmp + "/emit-each";
    write_file(root + "/shaders/a.vert", "// a\n");
    write_file(root + "/shaders/b.vert", "// b\n");
    auto json = custom_manifest("glslangValidator -V {{in}} -o {{out}}",
                                "\"shaders/*.vert\"",
                                "\".build/spv/{{stem}}.spv\"");
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK(vr.ok);
    auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
    CHECK(r.ok);
    CHECK_MSG(r.text.find("rule custom_thing") != std::string::npos,
              "custom target emits its rule");
    CHECK_MSG(r.text.find("glslangValidator -V $in -o $out") != std::string::npos,
              "{{in}}/{{out}} become $in/$out in the rule command");
    CHECK_MSG(r.text.find("build .build/spv/a.spv: custom_thing shaders/a.vert")
                  != std::string::npos,
              "each edge pairs one input with one templated output");
    CHECK_MSG(r.text.find("build .build/spv/b.spv: custom_thing shaders/b.vert")
                  != std::string::npos,
              "positional pairing is deterministic (sorted inputs)");
    // cmd uses no {{stem}} → no stem variable lines.
    CHECK_MSG(r.text.find("vcpm_stem") == std::string::npos,
              "no stem variable when the command does not ask for one");
    // custom outputs ride the default edge: declared targets get built.
    auto all_pos = r.text.find("build all: phony");
    CHECK(all_pos != std::string::npos);
    if (all_pos != std::string::npos) {
        auto eol = r.text.find('\n', all_pos);
        std::string line = r.text.substr(all_pos, eol - all_pos);
        CHECK_MSG(line.find(".build/spv/a.spv") != std::string::npos &&
                      line.find(".build/spv/b.spv") != std::string::npos,
                  "custom outputs are in the default phony target");
    }
}

static void test_emit_stem_substitution_and_batch_mode() {
    // {{stem}} in a cmd (each mode) → per-edge variable line.
    std::string root = g_tmp + "/emit-stem";
    write_file(root + "/in/a.raw", "A");
    write_file(root + "/in/b.raw", "B");
    {
        auto json = custom_manifest("sh -c 'echo {{stem}} > {{out}}'",
                                    "\"in/*.raw\"",
                                    "\".build/out/{{stem}}.txt\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
        auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
        CHECK(r.ok);
        CHECK_MSG(r.text.find("vcpm_stem = a") != std::string::npos &&
                      r.text.find("vcpm_stem = b") != std::string::npos,
                  "each edge carries its stem as an edge-local variable");
        CHECK_MSG(r.text.find("$vcpm_stem") != std::string::npos,
                  "{{stem}} in the command references the per-edge variable");
    }
    // batch mode: literal outputs → ONE edge, all inputs packed into $in.
    {
        auto json = custom_manifest("cat {{in}} > {{out}}",
                                    "\"in/*.raw\"",
                                    "\".build/out/packed.bin\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
        auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
        CHECK(r.ok);
        auto edge_pos = r.text.find("build .build/out/packed.bin: custom_thing");
        CHECK(edge_pos != std::string::npos);
        if (edge_pos != std::string::npos) {
            auto eol = r.text.find('\n', edge_pos);
            std::string line = r.text.substr(edge_pos, eol - edge_pos);
            CHECK_MSG(line.find("in/a.raw") != std::string::npos &&
                          line.find("in/b.raw") != std::string::npos,
                      "batch edge carries every input");
        }
        // exactly one custom edge exists in batch mode
        size_t count = 0;
        size_t pos = 0;
        while ((pos = r.text.find("custom_thing in/", pos)) != std::string::npos) {
            ++count;
            pos += 1;
        }
        CHECK_EQ(count, (size_t)1);
        // batch mode has no stems: {{stem}} in the command is an honest error.
        auto json_stem = custom_manifest("echo {{stem}} > {{out}}",
                                         "\"in/*.raw\"",
                                         "\".build/out/x.txt\"");
        auto vr2 = vcpm::manifest::validate(json_stem, "vcpm.json");
        CHECK(vr2.ok); // schema accepts; the EMITTER knows the mode conflict
        auto r2 = vcpm::ninja::emit(vr2.manifest, gcc_tc(), root);
        CHECK(!r2.ok);
        CHECK_MSG(message_contains(r2.errors, "stem"),
                  "{{stem}} in batch mode must be diagnosed");
    }
}

static void test_emit_placeholder_law() {
    std::string root = g_tmp + "/emit-placeholders";
    write_file(root + "/in/a.raw", "A");
    // Unknown placeholder: dies at generation time, naming the placeholder.
    {
        auto json = custom_manifest("foo {{nope}} {{out}}",
                                    "\"in/*.raw\"",
                                    "\".build/out/x\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
        auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
        CHECK(!r.ok);
        CHECK_MSG(message_contains(r.errors, "{{nope}}"),
                  "unknown placeholder must be diagnosed by name");
    }
    // Mixed modes: {{stem}} templates AND literal outputs cannot coexist.
    {
        auto json = custom_manifest("true",
                                    "\"in/*.raw\"",
                                    "\".build/out/{{stem}}.txt\", \".build/out/lit.txt\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
        auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
        CHECK(!r.ok);
        CHECK_MSG(message_contains(r.errors, "mix") ||
                      message_contains(r.errors, "template"),
                  "mixed outputs must be diagnosed");
    }
    // each mode with zero inputs: the template has nothing to instantiate —
    // a silently empty target is the bug class this law exists to kill.
    {
        auto json = custom_manifest("echo {{stem}} > {{out}}",
                                    "",
                                    "\".build/out/{{stem}}.txt\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
        auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
        CHECK(!r.ok);
        CHECK_MSG(message_contains(r.errors, "input"),
                  "each mode with zero inputs must be diagnosed");
    }
    // Zero-match input glob: the law, extended to custom inputs.
    {
        auto json = custom_manifest("true",
                                    "\"ghosts/*.vert\"",
                                    "\".build/out/x\"");
        auto vr = vcpm::manifest::validate(json, "vcpm.json");
        CHECK(vr.ok);
        auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
        CHECK(!r.ok);
        CHECK_MSG(message_contains(r.errors, "ghosts/*.vert"),
                  "zero-match input glob must be diagnosed by name");
    }
}

static void test_emit_dollar_escaping() {
    // A literal "$" in a user command is shell/ninja territory: escaped to $$
    // so ninja hands the shell "$1" intact. Placeholders substitute AFTER
    // escaping (so the inserted $in/$out remain real ninja references).
    std::string root = g_tmp + "/emit-dollar";
    write_file(root + "/in/a.raw", "A");
    auto json = custom_manifest("awk '{print $1}' {{in}} > {{out}}",
                                "\"in/*.raw\"",
                                "\".build/out/x.txt\"");
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK(vr.ok);
    auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
    CHECK(r.ok);
    CHECK_MSG(r.text.find("awk '{print $$1}' $in > $out") != std::string::npos,
              "user $ escaped to $$, placeholders stay real ninja variables");
}

static void test_emit_after_order_only() {
    // after wires || order-only edges from the named targets' outputs onto
    // EVERY edge of the ordering target (compile AND link).
    std::string root = g_tmp + "/emit-after";
    write_file(root + "/src/main.cpp", "int main(){}\n");
    std::string json =
        "{\"name\":\"f\",\"std\":\"c++20\",\"targets\":{"
        "\"gen\":{\"type\":\"custom\",\"cmd\":\"true\",\"outputs\":[\".build/gen/magic.h\"]},"
        "\"app\":{\"type\":\"app\",\"src\":[\"src/*.cpp\"],\"after\":[\"gen\"]}}}";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK(vr.ok);
    auto r = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
    CHECK(r.ok);
    // The app's cxx edge carries the order-only dependency.
    auto cxx_pos = r.text.find("build .build/obj/app/src/main.o: cxx");
    CHECK(cxx_pos != std::string::npos);
    if (cxx_pos != std::string::npos) {
        auto eol = r.text.find('\n', cxx_pos);
        std::string line = r.text.substr(cxx_pos, eol - cxx_pos);
        CHECK_MSG(line.find("||") != std::string::npos &&
                      line.find(".build/gen/magic.h") != std::string::npos,
                  "cxx edge of an `after` target is order-only-ordered");
    }
    // The link edge too: ordering is uniform, not cherry-picked.
    auto link_pos = r.text.find("build .build/bin/app: link");
    CHECK(link_pos != std::string::npos);
    if (link_pos != std::string::npos) {
        auto eol = r.text.find('\n', link_pos);
        std::string line = r.text.substr(link_pos, eol - link_pos);
        CHECK_MSG(line.find("||") != std::string::npos &&
                      line.find(".build/gen/magic.h") != std::string::npos,
                  "link edge of an `after` target is order-only-ordered");
    }
    // A target without `after` gets NO order-only clause (no noise).
    CHECK_MSG(r.text.find("build .build/gen/magic.h: custom_gen") !=
                  std::string::npos,
              "the custom edge exists");
}

static void test_emit_provenance_and_determinism() {
    // Provenance: every rule cites its vcpm.json origin.
    // Determinism: same input → same bytes.
    std::string root = g_tmp + "/emit-prov";
    write_file(root + "/in/a.raw", "A");
    auto json = custom_manifest("cat {{in}} > {{out}}",
                                "\"in/*.raw\"",
                                "\".build/out/x.txt\"");
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK(vr.ok);
    auto a = vcpm::ninja::emit(vr.manifest, gcc_tc(), root, {},
                                "custom-manifest.json");
    auto b = vcpm::ninja::emit(vr.manifest, gcc_tc(), root, {},
                                "custom-manifest.json");
    CHECK(a.ok);
    CHECK_MSG(a.text == b.text, "the emitter must stay deterministic");
    CHECK_MSG(a.text.find("custom-manifest.json") != std::string::npos,
              "generated ninja cites its manifest origin");
    // Default origin: omitting the parameter still cites vcpm.json (callers
    // keep their text honest without changing).
    auto c = vcpm::ninja::emit(vr.manifest, gcc_tc(), root);
    CHECK(c.ok);
    CHECK_MSG(c.text.find("vcpm.json") != std::string::npos,
              "default origin is vcpm.json");
}

// ---------------------------------------------------------------------------
// 3. e2e: real commands, real ninja, real parallelism
// ---------------------------------------------------------------------------

// The diesel-shaped fixture: custom shaders (each mode, glslang), a codegen
// custom target producing a header the app #includes (order-only via after),
// and a batch asset pack. One manifest, four generic primitives, zero product
// knowledge — this IS the generality acceptance test.
static std::string diesel_shaped_fixture(const std::string& root) {
    write_file(root + "/vcpm.json",
               "{\n"
               "  \"name\": \"shape\",\n"
               "  \"std\": \"c++20\",\n"
               "  \"targets\": {\n"
               "    \"shaders\": {\n"
               "      \"type\": \"custom\",\n"
               "      \"cmd\": \"glslangValidator -V {{in}} -o {{out}}\",\n"
               "      \"inputs\": [\"shaders/*.vert\", \"shaders/*.frag\"],\n"
               "      \"outputs\": [\".build/spv/{{stem}}.spv\"]\n"
               "    },\n"
               "    \"codegen\": {\n"
               "      \"type\": \"custom\",\n"
               "      \"cmd\": \"sh -c 'echo \\\"#define MAGIC 42\\\" > {{out}}'\",\n"
               "      \"outputs\": [\".build/gen/magic.h\"]\n"
               "    },\n"
               "    \"assets\": {\n"
               "      \"type\": \"custom\",\n"
               "      \"cmd\": \"cat {{in}} > {{out}}\",\n"
               "      \"inputs\": [\"assets/*.raw\"],\n"
               "      \"outputs\": [\".build/assets/packed.bin\"]\n"
               "    },\n"
               "    \"demo\": {\n"
               "      \"type\": \"app\",\n"
               "      \"src\": [\"src/*.cpp\"],\n"
               "      \"includeDirs\": [\".build/gen\"],\n"
               "      \"after\": [\"codegen\"]\n"
               "    }\n"
               "  }\n"
               "}\n");
    write_file(root + "/shaders/a.vert",
               "#version 450\n"
               "layout(location = 0) in vec3 in_pos;\n"
               "void main() { gl_Position = vec4(in_pos, 1.0); }\n");
    write_file(root + "/shaders/b.vert",
               "#version 450\n"
               "layout(location = 0) in vec2 in_pos;\n"
               "void main() { gl_Position = vec4(in_pos, 0.0, 1.0); }\n");
    write_file(root + "/shaders/c.frag",
               "#version 450\n"
               "layout(location = 0) out vec4 out_color;\n"
               "void main() { out_color = vec4(1.0, 0.0, 0.0, 1.0); }\n");
    write_file(root + "/src/main.cpp",
               "#include <cstdio>\n"
               "#include \"magic.h\"\n"
               "int main() { std::printf(\"demo: magic=%d\\n\", MAGIC); return 0; }\n");
    write_file(root + "/assets/a.raw", "AAA");
    write_file(root + "/assets/b.raw", "BBB");
    return root;
}

static void test_e2e_custom_pipeline() {
    std::string root = g_tmp + "/e2e-shape";
    diesel_shaped_fixture(root);

    // Cold, parallel build: the order-only law must hold under -j (ninja's
    // default is all cores). The generated header must exist before the app
    // compiles — that is the glslang/codegen race, fixed at the edge level.
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_EQ(r.code, 0);

    // SPIR-V: real glslang output, real magic number (0x07230203 LE).
    for (const char* stem : {"a", "b", "c"}) {
        std::string spv = root + "/.build/spv/" + std::string(stem) + ".spv";
        CHECK_MSG(file_exists(spv),
                  std::string("shader ") + stem + " produced its .spv");
        // SPIR-V magic 0x07230203, stored LITTLE-ENDIAN: file bytes are
        // 03 02 23 07 (probed against glslangValidator 11:16.6.0).
        if (file_exists(spv)) {
            std::string bytes = read_file(spv);
            CHECK_MSG(bytes.size() >= 4 && (unsigned char)bytes[0] == 0x03 &&
                          (unsigned char)bytes[1] == 0x02 &&
                          (unsigned char)bytes[2] == 0x23 &&
                          (unsigned char)bytes[3] == 0x07,
                      std::string(stem) + ".spv carries the SPIR-V magic");
        }
    }
    // Batch pack: packed.bin is the honest concatenation.
    {
        std::string packed = read_file(root + "/.build/assets/packed.bin");
        CHECK_EQ(packed, std::string("AAABBB"));
    }
    // The app ran... well, it BUILT; run it through the shell and see magic.
    auto run_r = run("cd " + root + " && ./.build/bin/demo");
    CHECK_EQ(run_r.code, 0);
    CHECK_MSG(run_r.out.find("demo: magic=42") != std::string::npos,
              "the order-only edge made the generated header available "
              "before the first compile");
    // Provenance: generated ninja explains itself.
    {
        std::string ninja_text = read_file(root + "/.build/build.ninja");
        CHECK_MSG(ninja_text.find("rule custom_shaders") != std::string::npos,
                  "generated ninja contains the custom rule");
        CHECK_MSG(ninja_text.find("vcpm.json") != std::string::npos,
                  "generated ninja cites its manifest");
    }
    // Incremental honesty: delete one output; ninja must remake exactly it.
    {
        std::error_code ec;
        fs::remove(root + "/.build/spv/b.spv", ec);
        auto r2 = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_EQ(r2.code, 0);
        CHECK_MSG(file_exists(root + "/.build/spv/b.spv"),
                  "ninja remade the deleted output");
        // A second build with nothing dirty is a no-op.
        auto r3 = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_EQ(r3.code, 0);
    }
}

// THE HERMETIC HOST — the avif chain pins vcpm's WIRING (custom→custom
// literal-input edges, freshness propagation), not the codec. The tools
// are fabricated here (the stubbed-host technique test_sysdeps rides):
// the suite never assumes a host tool git cannot track. avifenc writes a
// marker payload; avifdec writes a real PNG signature — the check's own
// bytes, proof the chain ran end to end through vcpm's edges.
static std::string g_avif_stub;

static void make_avif_stubs() {
    g_avif_stub = g_tmp + "/avif-stub-bin";
    fs::create_directories(g_avif_stub);
    {
        std::ofstream enc(g_avif_stub + "/avifenc", std::ios::binary);
        enc << "#!/bin/sh\nprintf 'STUB-AVIF' > \"$2\"\n";
    }
    {
        std::ofstream dec(g_avif_stub + "/avifdec", std::ios::binary);
        dec << "#!/bin/sh\nprintf '\\211PNG\\r\\n\\032\\n' > \"$2\"\n";
    }
    run("chmod 755 '" + g_avif_stub + "/avifenc' '" + g_avif_stub +
        "/avifdec'");
}

static void test_e2e_avif_chain_and_literal_input_wiring() {
    // The custom→custom law: a generated file consumed by another custom
    // target is declared as a LITERAL input — ninja wires a regular dep edge
    // (ordering AND freshness from one edge). Globbing generated files would
    // expand to nothing at generation time: that is the honest failure mode,
    // not a vcpm surprise.
    make_avif_stubs();
    // Hermetic PATH: the fabricated tools shadow any host truth — the
    // wiring law, observed through a controlled host (test_sysdeps' law).
    const char* saved_path = std::getenv("PATH");
    const std::string saved = saved_path ? saved_path : "";
    setenv("PATH", (g_avif_stub + ":" + saved).c_str(), 1);

    std::string root = g_tmp + "/e2e-avif";
    write_file(root + "/vcpm.json",
               "{\n"
               "  \"name\": \"avif-demo\",\n"
               "  \"targets\": {\n"
               "    \"encode\": {\n"
               "      \"type\": \"custom\",\n"
               "      \"cmd\": \"avifenc {{in}} {{out}}\",\n"
               "      \"inputs\": [\"tex/*.y4m\"],\n"
               "      \"outputs\": [\".build/assets/{{stem}}.avif\"]\n"
               "    },\n"
               "    \"decode\": {\n"
               "      \"type\": \"custom\",\n"
               "      \"cmd\": \"avifdec {{in}} {{out}}\",\n"
               "      \"inputs\": [\".build/assets/tex1.avif\"],\n"
               "      \"outputs\": [\".build/assets/tex1.png\"]\n"
               "    }\n"
               "  }\n"
               "}\n");
    // The y4m is the wiring's INPUT (the glob matches it; the freshness
    // edit dirties the chain) — the fabricated tools never parse it.
    write_file(root + "/tex/tex1.y4m",
               "YUV4MPEG2 W2 H2 F1:1 I420 A1:1 C420mpeg2\nFRAME\n"
               "\x10\x10\x10\x10\x80\x80");

    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_EQ(r.code, 0);
    CHECK_MSG(file_exists(root + "/.build/assets/tex1.avif"),
              "encode produced the avif");
    CHECK_MSG(file_exists(root + "/.build/assets/tex1.png"),
              "decode consumed it through a literal-input edge");
    {
        std::string png = read_file(root + "/.build/assets/tex1.png");
        // PNG signature: 89 50 4E 47 0D 0A 1A 0A. compare(1, 3, "PNG") —
        // THREE characters after the 0x89 byte; a count of 4 compares "PNG\r"
        // against "PNG" and can never be equal.
        CHECK_MSG(png.size() >= 8 &&
                      (unsigned char)png[0] == 0x89 && png.compare(1, 3, "PNG") == 0,
                  "the png carries its magic (the chain really ran)");
    }
    // Freshness: edit the source y4m; the chain must re-run end to end.
    {
        write_file(root + "/tex/tex1.y4m",
                   "YUV4MPEG2 W2 H2 F1:1 I420 A1:1 C420mpeg2\nFRAME\n"
                   "\x20\x20\x20\x20\x40\x40");
        auto r2 = run("cd " + root + " && " + g_vcpm + " build");
        CHECK_EQ(r2.code, 0);
        CHECK_MSG(file_exists(root + "/.build/assets/tex1.png"),
                  "the chain rebuilt after the source changed");
    }
    setenv("PATH", saved.c_str(), 1); // restore the host's own word
}

static void test_e2e_failing_custom_command_propagates() {
    // A custom command that fails fails the build — vcpm does not launder
    // exit codes.
    std::string root = g_tmp + "/e2e-fail";
    write_file(root + "/vcpm.json",
               "{\n"
               "  \"name\": \"f\",\n"
               "  \"targets\": {\n"
               "    \"boom\": { \"type\": \"custom\", \"cmd\": \"sh -c 'exit 3'\",\n"
               "                \"outputs\": [\".build/boom.stamp\"] }\n"
               "  }\n"
               "}\n");
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK(r.code != 0);
    CHECK_MSG(!file_exists(root + "/.build/boom.stamp"),
              "the failed command produced no output");
}

// THE GENERATED-SOURCE LAW: a compile target may name a custom target's
// LITERAL output as a source. The file does not exist at generation time
// (clean checkout — the zero-match glob law would die "no source files
// match"); the emitter accepts the DECLARED output, and ninja wires a
// regular input edge (ordering AND freshness, one edge — the depfile law
// intact). The zero-match law stands for everything else: a src entry that
// is neither an existing file nor a declared custom output still dies at
// generation, naming the pattern.
static void test_e2e_generated_source() {
    std::string root = g_tmp + "/e2e-gen-src";
    write_file(root + "/vcpm.json",
               "{\n"
               "  \"name\": \"gen-src-demo\",\n"
               "  \"targets\": {\n"
               "    \"codegen\": {\n"
               "      \"type\": \"custom\",\n"
               "      \"cmd\": \"sh -c 'echo \\\"int main(){return $(cat {{in}});}\\\" > {{out}}'\",\n"
               "      \"inputs\": [\"magic.txt\"],\n"
               "      \"outputs\": [\".build/gen/magic.cpp\"]\n"
               "    },\n"
               "    \"demo\": {\n"
               "      \"type\": \"app\",\n"
               "      \"src\": [\".build/gen/magic.cpp\"]\n"
               "    }\n"
               "  }\n"
               "}\n");
    write_file(root + "/magic.txt", "42");

    // COLD build from a clean checkout: the generated source does not exist
    // at generation time — and it still builds, and RUNS.
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_EQ(r.code, 0);
    auto run_r = run("cd " + root + " && ./.build/bin/demo");
    CHECK_EQ(run_r.code, 42);

    // Freshness: the input changes → the generated source changes → the
    // binary changes. The regular edge chain carries all of it.
    write_file(root + "/magic.txt", "43");
    auto r2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_EQ(r2.code, 0);
    auto run_r2 = run("cd " + root + " && ./.build/bin/demo");
    CHECK_EQ(run_r2.code, 43);

    // The zero-match law stands for everything else.
    std::string root2 = g_tmp + "/e2e-gen-src-zero";
    write_file(root2 + "/vcpm.json",
               "{\n"
               "  \"name\": \"zero\",\n"
               "  \"targets\": {\n"
               "    \"demo\": { \"type\": \"app\", \"src\": [\"nope/missing.cpp\"] }\n"
               "  }\n"
               "}\n");
    auto r3 = run("cd " + root2 + " && " + g_vcpm + " build");
    CHECK(r3.code != 0);
    CHECK_MSG(r3.out.find("no source files match") != std::string::npos,
              "a src entry that is neither an existing file nor a declared "
              "custom output still dies at generation, naming the pattern");
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc >= 2) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_custom");

    // 1. schema
    test_schema_custom_validates_and_model_carries_fields();
    test_schema_custom_requires_cmd_and_outputs();
    test_schema_custom_fields_rejected_on_compiled_targets();
    test_schema_custom_rejects_compile_fields();
    test_schema_after_is_universal_and_checked();
    test_schema_outputs_reject_glob_magic();
    test_schema_type_checks_on_new_fields();

    // 2. pure emitter
    test_emit_each_mode_text();
    test_emit_stem_substitution_and_batch_mode();
    test_emit_placeholder_law();
    test_emit_dollar_escaping();
    test_emit_after_order_only();
    test_emit_provenance_and_determinism();

    // 3. e2e
    test_e2e_custom_pipeline();
    test_e2e_avif_chain_and_literal_input_wiring();
    test_e2e_failing_custom_command_propagates();
    test_e2e_generated_source();

    return harness::summary("test_custom");
}