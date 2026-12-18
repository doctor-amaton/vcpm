// tests/test_v22_optchannel.cpp — V22-R5: THE PER-TARGET OPTIMIZE CHANNEL
//
// The dogfood (PVR_PSP2) proved the need: the GT .vcxproj files carry a
// PER-PROJECT <OptimizationLevel> (Level3 for the driver libs, Level2 for
// wsegl + the unittests), but vcpm had ONE global "optimize" for every
// target. A single knob cannot mirror per-project levels. This rung gives the
// target its OWN optimize.
//
// The laws pinned here, each a claim the implementation must honor:
//   1. THE PER-TARGET FIELD — a built-in target may carry "optimize": an
//      integer in 0..3. It is THIS target's optimization level, overriding the
//      global channel on the target's own compile edges. Absent = inherit the
//      global channel (the global "optimize" or "profile") unchanged.
//   2. THE DOMAIN LAW — per-target optimize must be an integer in 0..3; 9, -1,
//      or a string die at parse time with a positional diagnostic (the global
//      optimize's own domain, per-target).
//   3. THE CUSTOM EXCLUSION — a "custom" target with "optimize" dies naming the
//      member (custom targets have no compile edges — the src/unity/nasmFormat
//      precedent: exclusion is structural, not policed).
//   4. THE EMITTER LAW — the per-target level rides the target's OWN compile
//      edges, never the shared rule: two targets, two levels, each edge carries
//      its OWN. A target that declares none still rides the global channel.
//   5. NO PRODUCT KNOWLEDGE — the channel is a bare integer domain, exactly the
//      global optimize's; the schema holds zero opinion beyond the flag
//      translation (semantics in, flags out).

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

static std::string g_tmp;

// ---------------------------------------------------------------------------
// helpers (the house pattern: pure validate/emit, no binary invocation)
// ---------------------------------------------------------------------------

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v22opt-XXXXXX";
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

static vcpm::ninja::toolchain gcc_toolchain() {
    return vcpm::ninja::toolchain{"gcc", "gcc", "g++", "ar"};
}

static vcpm::ninja::result emit_fixture(const std::string& manifest_text,
                                        const std::string& fixture_root,
                                        vcpm::ninja::toolchain tc) {
    auto vr = vcpm::manifest::validate(manifest_text, "vcpm.json");
    if (!vr.ok) return {false, "", {"manifest did not validate"}};
    return vcpm::ninja::emit(vr.manifest, tc, fs::path(fixture_root));
}

static std::string errors_to_string(const vcpm::ninja::result& r) {
    std::string s;
    for (const auto& e : r.errors) s += e + "; ";
    return s;
}

static const char* k_opt_src = "int f(int x) { return x + 1; }\n";

// ---------------------------------------------------------------------------
// 1. the schema law: per-target optimize is an integer domain 0..3
// ---------------------------------------------------------------------------

static void test_schema_per_target_optimize_domain() {
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","src":["x.cpp"],"optimize":0}}})JSON",
                  "vcpm.json")
                  .ok,
              "per-target optimize:0 must validate");
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","src":["x.cpp"],"optimize":3}}})JSON",
                  "vcpm.json")
                  .ok,
              "per-target optimize:3 must validate");
    CHECK_MSG(!vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","src":["x.cpp"],"optimize":9}}})JSON",
                  "vcpm.json")
                  .ok,
              "per-target optimize:9 must die (domain 0..3)");
    CHECK_MSG(!vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","src":["x.cpp"],"optimize":-1}}})JSON",
                  "vcpm.json")
                  .ok,
              "per-target optimize:-1 must die (domain 0..3)");
    CHECK_MSG(!vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","src":["x.cpp"],"optimize":"3"}}})JSON",
                  "vcpm.json")
                  .ok,
              "per-target optimize must be an integer (a string dies)");
}

// ---------------------------------------------------------------------------
// 2. the custom exclusion: no compile edges, no optimize
// ---------------------------------------------------------------------------

static void test_schema_per_target_optimize_custom_dies() {
    auto vr = vcpm::manifest::validate(
        R"JSON({"name":"f","targets":{"t":{"type":"custom","cmd":"true","outputs":["o"],"optimize":3}}})JSON",
        "vcpm.json");
    CHECK_MSG(!vr.ok, "optimize has no meaning on a custom target");
}

// ---------------------------------------------------------------------------
// 3. the emitter law: two targets, two levels, each edge its OWN
//    (global optimize ABSENT — so the ONLY -O flags in the text are the
//    per-target ones, and rule pch contributes none)
// ---------------------------------------------------------------------------

static void test_emit_per_target_optimize_two_levels() {
    std::string root = g_tmp + "/two";
    write_file(root + "/src/hot/a.cpp", k_opt_src);
    write_file(root + "/src/cold/b.cpp", k_opt_src);
    const char* manifest = R"JSON({
  "name": "optfixture",
  "std": "c++20",
  "targets": {
    "hot":  { "type": "lib", "src": ["src/hot/a.cpp"],  "optimize": 3 },
    "cold": { "type": "lib", "src": ["src/cold/b.cpp"], "optimize": 1 }
  }
})JSON";
    write_file(root + "/vcpm.json", manifest);
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(r.ok, "the two-level manifest must emit, got: " + errors_to_string(r));
    CHECK_MSG(count_occurrences(r.text, "-O3") == 1,
              "hot's compile edge carries -O3 exactly once");
    CHECK_MSG(count_occurrences(r.text, "-O1") == 1,
              "cold's compile edge carries -O1 exactly once");
}

// ---------------------------------------------------------------------------
// 4. the override law: per-target beats the global channel
//    (global is -O3; special declares 1 — if the override were ignored,
//    special would carry -O3 and -O1 would never appear)
// ---------------------------------------------------------------------------

static void test_emit_per_target_optimize_overrides_global() {
    std::string root = g_tmp + "/override";
    write_file(root + "/src/special/a.cpp", k_opt_src);
    const char* manifest = R"JSON({
  "name": "optfixture",
  "std": "c++20",
  "optimize": 3,
  "targets": {
    "special": { "type": "lib", "src": ["src/special/a.cpp"], "optimize": 1 }
  }
})JSON";
    write_file(root + "/vcpm.json", manifest);
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(r.ok, "the override manifest must emit, got: " + errors_to_string(r));
    CHECK_MSG(count_occurrences(r.text, "-O1") == 1,
              "special's per-target -O1 overrides the global -O3");
}

// ---------------------------------------------------------------------------
// 5. the inheritance law: a target that declares NO optimize still rides the
//    global channel (the global -O2 must reach the target's compile edge —
//    counted as 2: the target's cppflags + the shared rule pch, which bakes
//    the global flag; a target that inherits nothing would leave only 1)
// ---------------------------------------------------------------------------

static void test_emit_per_target_optimize_absent_inherits_global() {
    std::string root = g_tmp + "/inherit";
    write_file(root + "/src/normal/a.cpp", k_opt_src);
    const char* manifest = R"JSON({
  "name": "optfixture",
  "std": "c++20",
  "optimize": 2,
  "targets": {
    "normal": { "type": "lib", "src": ["src/normal/a.cpp"] }
  }
})JSON";
    write_file(root + "/vcpm.json", manifest);
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(r.ok, "the inherit manifest must emit, got: " + errors_to_string(r));
    CHECK_MSG(count_occurrences(r.text, "-O2") == 2,
              "a target without per-target optimize inherits the global -O2");
}

int main() {
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_v22_optchannel");

    test_schema_per_target_optimize_domain();
    test_schema_per_target_optimize_custom_dies();
    test_emit_per_target_optimize_two_levels();
    test_emit_per_target_optimize_overrides_global();
    test_emit_per_target_optimize_absent_inherits_global();

    std::filesystem::remove_all(g_tmp);
    return harness::summary("test_v22_optchannel");
}