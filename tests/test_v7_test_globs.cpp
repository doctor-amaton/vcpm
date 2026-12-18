// tests/test_v7_test_globs.cpp — the V7 contract: test-suite glob discovery.
//
// The laws pinned here (MILESTONES.md V7):
//
//   1. PER-FILE TEST EXPANSION — a "type": "test" target whose src contains a
//      glob expands each matched file into its OWN standalone test executable
//      (named after the file stem), inheriting deps/includeDirs/std/warnings/
//      optimize/after. Adding tests/test_m19_new_feature.cpp requires ZERO
//      edits to vcpm.json.
//   2. THE ASYMMETRY IS THE SEMANTICS — explicit (magic-free) src stays a
//      single binary named after the target (multi-file suites still supported);
//      app/lib targets keep the V2 merged-single-binary behavior. Only test
//      targets expand per file, and only when magic is present.
//   3. DETERMINISTIC ORDERING — matched files sort lexicographically; the same
//      disk state produces byte-identical build.ninja, always.
//   4. RE-GLOBBING — globs are re-evaluated at every generation: a new test
//      file on disk becomes a new binary on the next `vcpm build`.
//   5. OUTPUT COLLISIONS DIE AT GENERATION TIME — two sources with the same
//      stem (tests/unit/test.cpp + tests/specs/test.cpp) claim the same
//      .build/bin/<stem>; that is a precise diagnostic, not a ninja mystery.
//   6. vcpm test [pattern] — no argument: the test script runs (CLI contract
//      unchanged). A pattern argument filters test binaries by case-sensitive
//      substring of the binary stem and runs ONLY the matches, aggregated with
//      the same tail-40 discipline. A pattern matching nothing is an error,
//      never a silent pass.
//
// E2E tests compile and RUN real binaries with the real ninja. Magic numbers
// are evidence; every literal below is a claim the implementation must honor.

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <sys/stat.h>
#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (the V2 idiom: harness macros, popen capture, mkdtemp)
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
    char tmpl[] = "/tmp/vcpm-v7-XXXXXX";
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

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// The V7 fixture manifest: a static lib, a GLOB test target (the star of the
// show), a LITERAL test target (the asymmetry pin), and an app. Layout:
//   src/mathlib/{add.hpp,add.cpp}   publicIncludeDirs: src/mathlib
//   tests/test_alpha.cpp            includes add.hpp -> proves -I propagation
//   tests/test_beta.cpp             includes add.hpp
//   tests/test_gamma.cpp            45 lines + "gamma ok", EXITS 1 (failure
//                                   aggregation evidence)
//   solo/main.cpp                   literal src -> single binary "solo"
//   app/{main.cpp,extra.cpp}        glob -> merged single binary "appdemo"
static const char* k_manifest_v7 = R"JSON({
  "name": "v7fixture",
  "std": "c++20",
  "warnings": true,
  "optimize": 3,
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/*.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "static"
    },
    "suites": {
      "type": "test",
      "src": ["tests/*.cpp"],
      "deps": ["mathlib"],
      "includeDirs": ["inc"],
      "after": ["mathlib"]
    },
    "solo": {
      "type": "test",
      "src": ["solo/main.cpp"],
      "deps": ["mathlib"]
    },
    "appdemo": {
      "type": "app",
      "src": ["app/*.cpp"],
      "deps": ["mathlib"]
    }
  },
  "scripts": {
    "test": "echo v7-script-ran",
    "start": "./.build/bin/appdemo"
  }
})JSON";

static const char* k_add_hpp = "#pragma once\nint add(int, int);\n";
static const char* k_add_cpp = "#include \"add.hpp\"\nint add(int a, int b) { return a + b; }\n";
static const char* k_alpha_cpp =
    "#include \"add.hpp\"\n#include <cstdio>\n"
    "int main() { if (add(2, 3) != 5) return 1;\n"
    "  std::printf(\"alpha ok\\n\"); return 0; }\n";
static const char* k_beta_cpp =
    "#include \"add.hpp\"\n#include <cstdio>\n"
    "int main() { if (add(7, 8) != 15) return 1;\n"
    "  std::printf(\"beta ok\\n\"); return 0; }\n";
static const char* k_delta_cpp =
    "#include \"add.hpp\"\n#include <cstdio>\n"
    "int main() { if (add(1, 1) != 2) return 1;\n"
    "  std::printf(\"delta ok\\n\"); return 0; }\n";
static const char* k_gamma_cpp =
    "#include <cstdio>\n"
    "int main() { for (int i = 1; i <= 45; ++i) std::printf(\"gline-%02d\\n\", i);\n"
    "  std::printf(\"gamma ok\\n\"); return 1; }\n";
static const char* k_solo_cpp =
    "#include \"add.hpp\"\n#include <cstdio>\n"
    "int main() { if (add(4, 5) != 9) return 1;\n"
    "  std::printf(\"solo ok\\n\"); return 0; }\n";
static const char* k_app_main =
    "#include <cstdio>\nint extra();\n"
    "int main() { extra(); std::printf(\"appdemo ok\\n\"); return 0; }\n";
static const char* k_app_extra = "int extra() { return 7; }\n";

// Writes the full V7 fixture project (manifest + alpha/beta/gamma + solo +
// app + mathlib) under a fresh subdir of g_tmp. Returns the project root.
static std::string make_v7_fixture(const std::string& name) {
    const std::string root = g_tmp + "/" + name;
    write_file(root + "/vcpm.json", k_manifest_v7);
    write_file(root + "/src/mathlib/add.hpp", k_add_hpp);
    write_file(root + "/src/mathlib/add.cpp", k_add_cpp);
    write_file(root + "/tests/test_alpha.cpp", k_alpha_cpp);
    write_file(root + "/tests/test_beta.cpp", k_beta_cpp);
    write_file(root + "/tests/test_gamma.cpp", k_gamma_cpp);
    write_file(root + "/solo/main.cpp", k_solo_cpp);
    write_file(root + "/app/main.cpp", k_app_main);
    write_file(root + "/app/extra.cpp", k_app_extra);
    return root;
}

static vcpm::ninja::result emit_fixture(const std::string& manifest_text,
                                         const std::string& root) {
    const auto vr = vcpm::manifest::validate(manifest_text, "vcpm.json");
    if (!vr.ok) {
        // validation errors are objects with .message; the emitter's errors are
        // plain strings. Bridge them honestly.
        std::vector<std::string> errs;
        for (const auto& e : vr.errors) errs.push_back(e.message);
        return {false, "", errs};
    }
    return vcpm::ninja::emit(vr.manifest, gcc_toolchain(), fs::path(root));
}

static const char* k_app_main_without_extra =
    "#include <cstdio>\nint main() { std::printf(\"appdemo ok\\n\"); return 0; }\n";

// Count the ": link " edges whose input list carries the mathlib archive —
// the deps-inheritance witness for every expanded binary.
static int count_link_edges_with_lib(const std::string& text) {
    int n = 0;
    size_t pos = 0;
    while ((pos = text.find(": link ", pos)) != std::string::npos) {
        const auto eol = text.find('\n', pos);
        const std::string line = text.substr(pos, eol - pos);
        if (line.find(".build/bin/libmathlib.a") != std::string::npos) ++n;
        pos = eol;
    }
    return n;
}

// ---------------------------------------------------------------------------
// 1. Per-file expansion: the core V7 law
// ---------------------------------------------------------------------------

static void test_glob_test_target_expands_per_file() {
    const std::string root = make_v7_fixture("expand");
    const auto r = emit_fixture(k_manifest_v7, root);
    CHECK_MSG(r.ok, "V7 fixture must emit, got: " +
               [r] {
                   std::string s;
                   for (auto& e : r.errors) s += e + "; ";
                   return s;
               }());
    // Each matched test file becomes its OWN binary, named after the stem.
    CHECK_MSG(r.text.find(".build/bin/test_alpha: link") != std::string::npos,
              "test_alpha must be an independent binary");
    CHECK_MSG(r.text.find(".build/bin/test_beta: link") != std::string::npos,
              "test_beta must be an independent binary");
    CHECK_MSG(r.text.find(".build/bin/test_gamma: link") != std::string::npos,
              "test_gamma must be an independent binary");
    // The TARGET NAME is no longer a binary: glob test targets expand per file.
    CHECK_MSG(r.text.find(".build/bin/suites") == std::string::npos,
              "the target name must not name a binary once its src globs");
    // Object edges ride the target-name obj dir (V2 layout, unchanged).
    CHECK_MSG(r.text.find(".build/obj/suites/tests/test_alpha.o") !=
                  std::string::npos,
              "object path keeps the target-name obj dir");
    // Deps inheritance: every test binary links the lib archive — the three
    // expanded suites + solo + appdemo all declare deps:["mathlib"], so all
    // five link edges carry it.
    CHECK_EQ(count_link_edges_with_lib(r.text), 5);
}

static void test_expansion_order_is_deterministic() {
    const std::string root = make_v7_fixture("order");
    const auto a = emit_fixture(k_manifest_v7, root);
    const auto b = emit_fixture(k_manifest_v7, root);
    CHECK(a.ok && b.ok);
    // Same disk state -> byte-identical build.ninja. The determinism law.
    CHECK_MSG(a.text == b.text, "two emits of the same state must be identical");
    // The default edge lists the expanded binaries in lexicographic order.
    auto pos = a.text.find("build all: phony ");
    CHECK(pos != std::string::npos);
    if (pos != std::string::npos) {
        const auto eol = a.text.find('\n', pos);
        const std::string line = a.text.substr(pos, eol - pos);
        const auto alpha = line.find(".build/bin/test_alpha");
        const auto beta = line.find(".build/bin/test_beta");
        const auto gamma = line.find(".build/bin/test_gamma");
        CHECK(alpha != std::string::npos && beta != std::string::npos &&
              gamma != std::string::npos);
        CHECK_MSG(alpha < beta && beta < gamma,
                  "all must list the expanded binaries in stem order");
        // The literal test target still names its own binary.
        CHECK_MSG(line.find(".build/bin/solo") != std::string::npos,
                  "the literal test target's binary rides the default edge");
    }
}

static void test_expansion_inherits_target_semantics() {
    const std::string root = make_v7_fixture("inherit");
    const auto r = emit_fixture(k_manifest_v7, root);
    CHECK(r.ok);
    // includeDirs + publicIncludeDirs propagation reach EVERY expanded object.
    const size_t alpha_objects =
        count_occurrences(r.text, ".build/obj/suites/tests/test_alpha.o");
    CHECK(alpha_objects >= 1);
    CHECK_MSG(r.text.find("-Iinc") != std::string::npos,
              "the target's includeDirs must reach the expanded compiles");
    CHECK_MSG(count_occurrences(r.text, "-Isrc/mathlib") >= 3,
              "publicIncludeDirs must reach lib + consumers (V2 law holds)");
    // `after` order-only edges: every expanded object edge waits for mathlib.
    CHECK_MSG(count_occurrences(r.text, "|| .build/bin/libmathlib.a") >= 3,
              "after must order every expanded binary behind mathlib");
    // Semantic flags ride the shared rule (semantics in, flags out).
    CHECK_MSG(r.text.find("-std=c++20") != std::string::npos,
              "the std semantic must reach the expanded compiles");
}

// ---------------------------------------------------------------------------
// 2. The asymmetry is the semantics: magic expands, literals merge
// ---------------------------------------------------------------------------

static void test_literal_test_target_stays_single_binary() {
    const std::string root = make_v7_fixture("literal");
    const auto r = emit_fixture(k_manifest_v7, root);
    CHECK(r.ok);
    // The solo target's src is magic-free: ONE binary named after the target.
    CHECK_MSG(r.text.find(".build/bin/solo: link") != std::string::npos,
              "a magic-free test target stays a single binary");
    // ...and the file stem does NOT become a binary name.
    CHECK_MSG(r.text.find(".build/bin/main") == std::string::npos,
              "literal src must not trigger per-file expansion");
}

static void test_app_glob_stays_single_binary() {
    const std::string root = make_v7_fixture("appglob");
    const auto r = emit_fixture(k_manifest_v7, root);
    CHECK(r.ok);
    // App targets keep the V2 merged behavior even with a glob src: two
    // sources (main.cpp + extra.cpp) -> ONE binary named after the target.
    CHECK_MSG(r.text.find(".build/bin/appdemo: link") != std::string::npos,
              "app glob merges into one binary (V2 behavior unchanged)");
    CHECK_MSG(r.text.find(".build/bin/extra") == std::string::npos,
              "app sources must not expand per file");
    CHECK_MSG(r.text.find(".build/obj/appdemo/app/main.o") != std::string::npos &&
                  r.text.find(".build/obj/appdemo/app/extra.o") !=
                      std::string::npos,
              "both app sources still compile into the one binary");
}

// ---------------------------------------------------------------------------
// 3. Error laws: zero-match and stem collisions die at generation time
// ---------------------------------------------------------------------------

static void test_zero_match_glob_in_test_target_is_error() {
    const std::string root = g_tmp + "/zero-match";
    write_file(root + "/vcpm.json", k_manifest_v7);
    write_file(root + "/src/mathlib/add.hpp", k_add_hpp);
    write_file(root + "/src/mathlib/add.cpp", k_add_cpp);
    write_file(root + "/solo/main.cpp", k_solo_cpp);
    write_file(root + "/app/main.cpp", k_app_main);
    write_file(root + "/app/extra.cpp", k_app_extra);
    // NO tests/*.cpp on disk: the suites glob matches nothing.
    const auto r = emit_fixture(k_manifest_v7, root);
    CHECK_MSG(!r.ok, "a test glob matching nothing must not pass silently");
    CHECK_MSG(!r.errors.empty() &&
                  r.errors[0].find("tests/*.cpp") != std::string::npos,
                  "the diagnostic must name the glob");
}

static void test_same_stem_collision_is_diagnosed() {
    const std::string root = g_tmp + "/stem-collision";
    const std::string manifest = R"JSON({
      "name": "f",
      "targets": {
        "t1": { "type": "test", "src": ["tests/*/test.cpp"] },
        "t2": { "type": "test", "src": ["tests/*/test.cpp"] }
      }
    })JSON";
    write_file(root + "/tests/unit/test.cpp",
               "#include <cstdio>\nint main() { std::printf(\"u\\n\"); }\n");
    write_file(root + "/specs/test.cpp",
               "#include <cstdio>\nint main() { std::printf(\"s\\n\"); }\n");
    const auto r = emit_fixture(manifest, root);
    CHECK_MSG(!r.ok, "two files claiming one output must not emit");
    bool named = false;
    for (const auto& e : r.errors)
        if (e.find(".build/bin/test") != std::string::npos) named = true;
    CHECK_MSG(named, "the diagnostic must name the colliding output");
}

static void test_app_test_stem_collision_is_diagnosed() {
    const std::string root = g_tmp + "/app-test-collision";
    const std::string manifest = R"JSON({
      "name": "f",
      "targets": {
        "runner": { "type": "app", "src": ["app/main.cpp"] },
        "suite": { "type": "test", "src": ["tests/*.cpp"] }
      }
    })JSON";
    write_file(root + "/app/main.cpp",
               "#include <cstdio>\nint main() { std::printf(\"r\\n\"); }\n");
    write_file(root + "/tests/runner.cpp",
               "#include <cstdio>\nint main() { std::printf(\"t\\n\"); }\n");
    // App "runner" -> .build/bin/runner; tests/runner.cpp expands to
    // .build/bin/runner. One output, two claimants: a precise error.
    const auto r = emit_fixture(manifest, root);
    CHECK_MSG(!r.ok, "an app/test stem collision must not emit");
    bool named = false;
    for (const auto& e : r.errors)
        if (e.find(".build/bin/runner") != std::string::npos) named = true;
    CHECK_MSG(named, "the diagnostic must name the colliding output");
}

// ---------------------------------------------------------------------------
// 4. E2E: re-globbing with zero manifest edits + byte-identical regeneration
// ---------------------------------------------------------------------------

static void test_e2e_reglob_zero_manifest_edits() {
    const std::string root = make_v7_fixture("reglob");
    auto first = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(first.code == 0, "initial build: " + first.out);
    CHECK(file_exists(root + "/.build/bin/test_alpha"));
    CHECK(file_exists(root + "/.build/bin/test_beta"));
    CHECK(file_exists(root + "/.build/bin/test_gamma"));
    // The expanded binaries actually RUN (real compile, real link, real exec).
    auto alpha = run(root + "/.build/bin/test_alpha");
    CHECK_MSG(alpha.code == 0 && alpha.out.find("alpha ok") != std::string::npos,
              "test_alpha must run: " + alpha.out);
    // Drop a new test file in. Zero manifest edits. Re-glob is the feature.
    write_file(root + "/tests/test_delta.cpp", k_delta_cpp);
    auto second = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(second.code == 0, "rebuild with new test file: " + second.out);
    CHECK_MSG(file_exists(root + "/.build/bin/test_delta"),
              "the new test file must become its own binary");
    auto delta = run(root + "/.build/bin/test_delta");
    CHECK_MSG(delta.code == 0 && delta.out.find("delta ok") != std::string::npos,
              "test_delta must run: " + delta.out);
    // Byte-identical regeneration: same disk state -> same bytes, twice.
    const std::string ninja_a = read_file(root + "/.build/build.ninja");
    run("cd " + root + " && " + g_vcpm + " build");
    const std::string ninja_b = read_file(root + "/.build/build.ninja");
    CHECK_MSG(ninja_a == ninja_b && !ninja_a.empty(),
              "regeneration must be byte-identical");
}

// ---------------------------------------------------------------------------
// 5. CLI: vcpm test [pattern] — the filtering contract
// ---------------------------------------------------------------------------

static void test_cli_test_no_args_runs_script() {
    const std::string root = make_v7_fixture("script");
    const auto r = run("cd " + root + " && " + g_vcpm + " test");
    CHECK_MSG(r.code == 0, "vcpm test must succeed: " + r.out);
    CHECK_MSG(r.out.find("v7-script-ran") != std::string::npos,
              "the no-arg contract is unchanged: the test script runs");
}

static void test_cli_test_pattern_filters() {
    const std::string root = make_v7_fixture("pattern");
    // Pattern selects by case-sensitive substring of the binary stem, and
    // runs ONLY the matches — selection comes from the manifest model, not
    // from filename archaeology on disk.
    const auto alpha = run("cd " + root + " && " + g_vcpm + " test alpha");
    CHECK_MSG(alpha.code == 0, "vcpm test alpha must succeed: " + alpha.out);
    CHECK_MSG(alpha.out.find("alpha ok") != std::string::npos,
              "the matched binary runs");
    CHECK_MSG(alpha.out.find("beta ok") == std::string::npos &&
                  alpha.out.find("gamma ok") == std::string::npos &&
                  alpha.out.find("solo ok") == std::string::npos,
              "unmatched test binaries must NOT run");
    // A failing matched binary makes the command fail (honest aggregation).
    const auto gamma = run("cd " + root + " && " + g_vcpm + " test gamma");
    CHECK_MSG(gamma.code != 0, "a failing test binary must fail vcpm test");
    CHECK_MSG(gamma.out.find("gamma ok") != std::string::npos,
              "the failing binary's output is surfaced");
    // The tail-40 discipline applies to the pattern path too: gamma prints
    // 46 lines; only the last 40 survive.
    CHECK_MSG(gamma.out.find("(truncated:") != std::string::npos,
              "the pattern path must honor the tail-40 log discipline");
    CHECK_MSG(gamma.out.find("gline-01") == std::string::npos &&
                  gamma.out.find("gline-45") != std::string::npos,
              "truncation keeps the LAST 40 lines");
    // A broad pattern runs every match (alpha+beta pass, gamma fails -> 1).
    const auto broad = run("cd " + root + " && " + g_vcpm + " test test_");
    CHECK_MSG(broad.code != 0, "gamma's failure must aggregate into the code");
    CHECK_MSG(broad.out.find("alpha ok") != std::string::npos &&
                  broad.out.find("beta ok") != std::string::npos &&
                  broad.out.find("gamma ok") != std::string::npos,
              "a broad pattern runs all matching binaries");
    // A pattern matching nothing is an error, never a silent pass.
    const auto none = run("cd " + root + " && " + g_vcpm + " test zzz");
    CHECK_MSG(none.code != 0, "a zero-match pattern must fail");
    CHECK_MSG(none.out.find("no test binaries match") != std::string::npos,
              "the diagnostic must say what matched nothing");
}

static void test_cli_pattern_ignores_stale_binaries() {
    const std::string root = make_v7_fixture("stale");
    // Fabricate a binary the manifest does not know about. Selection must come
    // from the model, not the disk: a stale .build/bin/test_ghost never runs.
    write_file(root + "/.build/bin/test_ghost",
               "#!/bin/sh\necho ghost ok\n");
    run("chmod +x " + root + "/.build/bin/test_ghost");
    const auto r = run("cd " + root + " && " + g_vcpm + " test ghost");
    CHECK_MSG(r.code != 0, "a stale binary is not a declared test");
    CHECK_MSG(r.out.find("ghost ok") == std::string::npos,
              "selection is manifest-driven, never filename archaeology");
}

static void test_cli_pattern_works_without_test_targets() {
    const std::string root = g_tmp + "/no-tests";
    write_file(root + "/vcpm.json",
               R"JSON({"name": "f", "targets": {
                 "appdemo": {"type": "app", "src": ["app/main.cpp"]}
               }})JSON");
    write_file(root + "/app/main.cpp", k_app_main_without_extra);
    const auto r = run("cd " + root + " && " + g_vcpm + " test anything");
    CHECK_MSG(r.code != 0, "zero test targets must fail a pattern filter");
    CHECK_MSG(r.out.find("no test binaries match") != std::string::npos,
              "the diagnostic names the emptiness");
}

static void test_cli_test_manifest_path_argument_still_works() {
    const std::string root = make_v7_fixture("manifest-arg");
    // The V2-era contract: `vcpm test <path>` treats an EXISTING FILE argument
    // as the manifest path. Pattern filtering must not break it.
    const auto r = run("cd " + g_tmp + " && " + g_vcpm + " test " +
                       root + "/vcpm.json");
    CHECK_MSG(r.code == 0, "a file argument is still a manifest path: " + r.out);
    CHECK_MSG(r.out.find("v7-script-ran") != std::string::npos,
              "the script ran for the manifest-path argument");
}

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_v7_test_globs");
    // R5 containment: hermetic probe-cache home (never the real ~/.vcpm).
    setenv("VCPM_CACHE_HOME", (g_tmp + "/cache").c_str(), 1);

    test_glob_test_target_expands_per_file();
    test_expansion_order_is_deterministic();
    test_expansion_inherits_target_semantics();
    test_literal_test_target_stays_single_binary();
    test_app_glob_stays_single_binary();
    test_zero_match_glob_in_test_target_is_error();
    test_same_stem_collision_is_diagnosed();
    test_app_test_stem_collision_is_diagnosed();
    test_e2e_reglob_zero_manifest_edits();
    test_cli_test_no_args_runs_script();
    test_cli_test_pattern_filters();
    test_cli_pattern_ignores_stale_binaries();
    test_cli_pattern_works_without_test_targets();
    test_cli_test_manifest_path_argument_still_works();
    return harness::summary("test_v7_test_globs");
}