// tests/test_ninja.cpp — the contract: manifest → build.ninja → real builds.
//
// The laws pinned here:
//
//   1. SEMANTICS IN, FLAGS OUT — the manifest declares meaning (std, warnings,
//      optimize); the emitter translates meaning into probed toolchain flags.
//      Raw flags never leak into vcpm.json (the schema still rejects them).
//   2. HEADER TRACKING IS A RULE — every cxx rule carries -MMD -MF $out.d,
//      deps = gcc, depfile = $out.d. Proven end-to-end: editing a header
//      recompiles its dependents. The silent-failure class of bug, dead on arrival.
//   3. GLOBS EXPAND AT GENERATION TIME — adding tests/x.cpp requires ZERO
//      manifest edits; `vcpm build` picks it up.
//   4. LIB PROPAGATION — publicIncludeDirs flows from a lib to every target
//      listing it in deps; archives/shared objects land in deterministic paths.
//   5. DETERMINISM — same input → same bytes, always (the emitter is testable
//      without invoking a compiler, and CI can diff generated files).
//   6. CLI — build/test/run verbs; exit codes propagate; test-script logs are
//      truncated to the last 40 lines.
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
// globals & helpers
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                  // per-run fixture dir
static std::string g_gcc;                  // probed compiler for pure-emit tests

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

static long long file_mtime(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return -1;
    return static_cast<long long>(st.st_mtime);
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v2-XXXXXX";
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

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// The fixture manifest: a static lib consumed by an app and a test.
// Layout (exact, load-bearing):
//   src/mathlib/{add.hpp,add.cpp,mul.hpp,mul.cpp}
//   app/main.cpp            includes "add.hpp" (proves publicIncludeDirs)
//   tests/add_test.cpp      includes both headers, exercises the lib
static const char* k_manifest_static = R"JSON({
  "name": "fixture",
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
    "demo": {
      "type": "app",
      "src": ["app/*.cpp"],
      "deps": ["mathlib"]
    },
    "unittest": {
      "type": "test",
      "src": ["tests/*.cpp"],
      "deps": ["mathlib"]
    }
  },
  "scripts": {
    "start": "./.build/bin/demo",
    "test": "./.build/bin/add_test"
  }
})JSON";

static const char* k_manifest_shared = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/*.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "shared"
    },
    "demo": {
      "type": "app",
      "src": ["app/*.cpp"],
      "deps": ["mathlib"]
    }
  },
  "scripts": { "start": "./.build/bin/demo" }
})JSON";

static const char* k_add_hpp = "#pragma once\nint add(int, int);\n";
static const char* k_add_cpp = "#include \"add.hpp\"\nint add(int a, int b) { return a + b; }\n";
static const char* k_mul_hpp = "#pragma once\nint mul(int, int);\n";
static const char* k_mul_cpp = "#include \"mul.hpp\"\nint mul(int a, int b) { return a * b; }\n";

static const char* k_main_cpp =
    "#include \"add.hpp\"\n"
    "#include <cstdio>\n"
    "int main() { std::printf(\"demo: add(2,3)=%d\\n\", add(2, 3)); return 0; }\n";

static const char* k_test_cpp =
    "#include \"add.hpp\"\n#include \"mul.hpp\"\n#include <cstdio>\n"
    "int main() {\n"
    "  if (add(2, 3) != 5) { std::printf(\"FAIL add\\n\"); return 1; }\n"
    "  if (mul(3, 4) != 12) { std::printf(\"FAIL mul\\n\"); return 1; }\n"
    "  std::printf(\"unittest ok\\n\");\n"
    "  return 0;\n}\n";

// Writes the fixture tree under root; returns the manifest path.
static std::string make_fixture(const std::string& root, const std::string& manifest_text) {
    write_file(root + "/src/mathlib/add.hpp", k_add_hpp);
    write_file(root + "/src/mathlib/add.cpp", k_add_cpp);
    write_file(root + "/src/mathlib/mul.hpp", k_mul_hpp);
    write_file(root + "/src/mathlib/mul.cpp", k_mul_cpp);
    write_file(root + "/app/main.cpp", k_main_cpp);
    write_file(root + "/tests/add_test.cpp", k_test_cpp);
    write_file(root + "/vcpm.json", manifest_text);
    return root + "/vcpm.json";
}

static vcpm::ninja::toolchain gcc_toolchain() {
    return vcpm::ninja::toolchain{"gcc", "gcc", "g++", "ar"};
}

// ---------------------------------------------------------------------------
// 1. Schema extensions: src, deps, and the value domains
// ---------------------------------------------------------------------------

static void test_schema_accepts_v2_manifest() {
    auto vr = vcpm::manifest::validate(k_manifest_static, "vcpm.json");
    CHECK_MSG(vr.ok, "fixture manifest must validate, got: " +
                         [vr] {
                             std::string s;
                             for (auto& e : vr.errors) s += e.message + "; ";
                             return s;
                         }());
    CHECK_EQ(vr.manifest.targets.size(), 3u);
    // The model must carry the new fields through to the emitter.
    for (const auto& t : vr.manifest.targets) {
        if (t.name == "mathlib") {
            CHECK_EQ(t.src.size(), 1u);
            CHECK_EQ(t.src[0], std::string("src/mathlib/*.cpp"));
            CHECK_EQ(t.linkage, std::string("static"));
            CHECK_EQ(t.public_include_dirs.size(), 1u);
        } else if (t.name == "demo") {
            CHECK_EQ(t.deps.size(), 1u);
            CHECK_EQ(t.deps[0], std::string("mathlib"));
        }
    }
}

static void test_schema_src_must_be_array_of_strings() {
    auto not_array = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "src": "app/*.cpp" } }
})JSON", "vcpm.json");
    CHECK_MSG(!not_array.ok, "src must be an array");
    auto bad_element = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "src": [42] } }
})JSON", "vcpm.json");
    CHECK_MSG(!bad_element.ok, "src elements must be strings");
}

static void test_schema_deps_must_be_array_of_strings() {
    auto not_array = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "deps": "mathlib" } }
})JSON", "vcpm.json");
    CHECK_MSG(!not_array.ok, "target deps must be an array");
    auto bad_element = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "deps": [42] } }
})JSON", "vcpm.json");
    CHECK_MSG(!bad_element.ok, "deps elements must be strings");
}

static bool message_contains(const std::vector<vcpm::json::error>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.message.find(needle) != std::string::npos) return true;
    return false;
}

static void test_schema_deps_must_name_lib_targets() {
    auto unknown = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "deps": ["nosuchlib"] } }
})JSON", "vcpm.json");
    CHECK_MSG(!unknown.ok, "deps must name existing targets");
    CHECK_MSG(message_contains(unknown.errors, "nosuchlib"),
              "diagnostic must name the missing dep");
    auto app_as_dep = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": {
    "demo": { "type": "app" },
    "other": { "type": "app", "deps": ["demo"] }
  }
})JSON", "vcpm.json");
    CHECK_MSG(!app_as_dep.ok, "a dep must be a lib target, not an app");
}

static void test_schema_linkage_domain() {
    auto bad = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "core": { "type": "lib", "linkage": "dynamic" } }
})JSON", "vcpm.json");
    CHECK_MSG(!bad.ok, "linkage must be static|shared");
    auto ok_static = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "core": { "type": "lib", "linkage": "static" } }
})JSON", "vcpm.json");
    CHECK(ok_static.ok);
    auto ok_shared = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "core": { "type": "lib", "linkage": "shared" } }
})JSON", "vcpm.json");
    CHECK(ok_shared.ok);
    // linkage omitted defaults to static (semantic default, documented).
    auto omitted = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "core": { "type": "lib" } }
})JSON", "vcpm.json");
    CHECK(omitted.ok);
}

static void test_schema_std_domain() {
    auto bad = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "std": "c++98"
})JSON", "vcpm.json");
    CHECK_MSG(!bad.ok, "std=c++98 is outside the domain");
    for (const char* s : {"c++17", "c++20", "c++23"}) {
        auto good = vcpm::manifest::validate(std::string(R"JSON({"name":"f","std":")JSON") + s +
                                                 R"JSON("})JSON",
                                             "vcpm.json");
        CHECK_MSG(good.ok, std::string("std=") + s + " must be accepted");
    }
}

static void test_schema_optimize_range() {
    for (int level : {0, 1, 2, 3}) {
        auto good = vcpm::manifest::validate(
            std::string(R"JSON({"name":"f","optimize":)JSON") + std::to_string(level) + "} ",
            "vcpm.json");
        CHECK(good.ok);
    }
    auto high = vcpm::manifest::validate(R"JSON({"name":"f","optimize":9})JSON", "vcpm.json");
    CHECK_MSG(!high.ok, "optimize=9 is out of range");
    auto negative = vcpm::manifest::validate(R"JSON({"name":"f","optimize":-1})JSON", "vcpm.json");
    CHECK_MSG(!negative.ok, "optimize=-1 is out of range");
}

static void test_schema_still_rejects_unknown_fields() {
    // The closed schema stays closed: it grows KNOWN fields, not the frontier.
    auto unknown_target = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "srcs": ["x.cpp"] } }
})JSON", "vcpm.json");
    CHECK_MSG(!unknown_target.ok, "\"srcs\" (misspelling) must still be rejected");
    auto unknown_top = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "flags": "-O3"
})JSON", "vcpm.json");
    CHECK_MSG(!unknown_top.ok, "raw-flag top-level fields must still be rejected — semantics in, flags out");
}

// ---------------------------------------------------------------------------
// 2. The emitter: pure string claims (no compiler invocation)
// ---------------------------------------------------------------------------

static vcpm::ninja::result emit_fixture(const std::string& manifest_text,
                                         const std::string& fixture_root,
                                         vcpm::ninja::toolchain tc) {
    auto vr = vcpm::manifest::validate(manifest_text, "vcpm.json");
    if (!vr.ok) return {false, "", {"manifest did not validate"}};
    return vcpm::ninja::emit(vr.manifest, tc, fs::path(fixture_root));
}

static void test_emit_deterministic() {
    std::string root = g_tmp + "/det";
    make_fixture(root, k_manifest_static);
    auto a = emit_fixture(k_manifest_static, root, gcc_toolchain());
    auto b = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(a.ok);
    CHECK(b.ok);
    CHECK_MSG(a.text == b.text, "the emitter must be deterministic: same input → same bytes");
}

static void test_emit_header_and_rules() {
    std::string root = g_tmp + "/hdr";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    CHECK_MSG(r.text.find("generated by vcpm") != std::string::npos,
              "generated files must announce their origin");
    CHECK_MSG(r.text.find("DO NOT EDIT") != std::string::npos,
              "generated files must warn against hand-editing");
    CHECK_MSG(r.text.find("rule cxx") != std::string::npos, "cxx rule");
    CHECK_MSG(r.text.find("rule ar") != std::string::npos, "ar rule (static lib)");
    CHECK_MSG(r.text.find("build all: phony") != std::string::npos, "default phony target");
}

static void test_emit_depfile_invariant() {
    // The header-tracking law: every cxx rule carries -MMD -MF $out.d,
    // deps = gcc, depfile = $out.d. Text-pinned here; proven end-to-end
    // further down.
    std::string root = g_tmp + "/dep";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    CHECK_MSG(r.text.find("-MMD -MF $out.d") != std::string::npos,
              "cxx command must emit gcc depfiles");
    CHECK_MSG(r.text.find("depfile = $out.d") != std::string::npos,
              "cxx rule must declare the depfile");
    CHECK_MSG(r.text.find("deps = gcc") != std::string::npos,
              "cxx rule must use gcc dep parsing");
}

static void test_emit_link_trace_depfile() {
    // The staleness law: -l flags are invisible strings to ninja — the
    // freshness graph cannot see .dependencies archives, so a replaced
    // archive ships silently stale (diesel: libSDL3.a grew the
    // SDL_GPU vulkan backend, the binary kept the old one, "no work to do"
    // was a lie). The link edge must record what the linker actually opened:
    // -Wl,-t (GNU ld ground truth) traces every file, and the emitter
    // synthesizes a make depfile from the trace. msvc keeps its own command;
    // link.exe has no equivalent trace flag — divergence documented, not hidden.
    std::string root = g_tmp + "/linktrace";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    CHECK_MSG(r.text.find("-Wl,-t") != std::string::npos,
              "gcc-family link rules must ask the linker to trace opened files");
    CHECK_MSG(r.text.find(">$out.trace") != std::string::npos,
              "the linker trace must be captured to a file, not printed");
    CHECK_MSG(r.text.find("> $out.link.d") != std::string::npos,
              "the trace must be synthesized into a make depfile");
    CHECK_MSG(r.text.find("depfile = $out.link.d") != std::string::npos,
              "the link rule must declare the synthesized depfile");
    CHECK_MSG(r.text.find("rm -f $out.trace") != std::string::npos,
              "the trace scratch file must not be left behind");
    // rule link + rule solink: both link-ish rules carry the mechanism.
    CHECK_EQ(count_occurrences(r.text, "-Wl,-t"), 2);
    // MSVC family: no gcc trace flags.
    auto vr = vcpm::manifest::validate(k_manifest_static, "vcpm.json");
    CHECK(vr.ok);
    auto mr = vcpm::ninja::emit(vr.manifest,
                                 vcpm::ninja::toolchain{"msvc", "", "cl.exe", "lib.exe"},
                                 fs::path(root));
    CHECK(mr.ok);
    CHECK_MSG(mr.text.find("-Wl,-t") == std::string::npos,
              "msvc link rules must not carry gcc linker trace flags");
}

static void test_emit_semantic_flags() {
    std::string root = g_tmp + "/sem";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    CHECK_MSG(r.text.find("-std=c++20") != std::string::npos, "std semantics → flag");
    CHECK_MSG(r.text.find("-Wall -Wextra") != std::string::npos,
              "warnings semantics → flags");
    CHECK_MSG(r.text.find("-O3") != std::string::npos, "optimize semantics → flag");
}

static void test_emit_semantic_flags_msvc_family() {
    // MSVC translation is pinned as pure text (no MSVC on this box): the
    // emitter's flag table must know the family even where it cannot run.
    std::string root = g_tmp + "/msvc";
    make_fixture(root, k_manifest_static);
    auto vr = vcpm::manifest::validate(k_manifest_static, "vcpm.json");
    CHECK(vr.ok);
    auto r = vcpm::ninja::emit(vr.manifest,
                                vcpm::ninja::toolchain{"msvc", "", "cl.exe", "lib.exe"},
                                fs::path(root));
    CHECK(r.ok);
    CHECK_MSG(r.text.find("/std:c++20") != std::string::npos, "msvc std flag");
    CHECK_MSG(r.text.find("/W4") != std::string::npos, "msvc warnings flag");
    CHECK_MSG(r.text.find("/O2") != std::string::npos, "msvc optimize flag");
    CHECK_MSG(r.text.find("deps = msvc") != std::string::npos, "msvc dep parsing");
    CHECK_MSG(r.text.find("-MMD") == std::string::npos,
              "msvc rules must not carry gcc depfile flags");
    CHECK_MSG(r.text.find("lib.exe") != std::string::npos, "msvc archive tool");
}

static void test_emit_globs_expand() {
    std::string root = g_tmp + "/glob";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    // Both mathlib sources match src/mathlib/*.cpp; both get object edges.
    CHECK_MSG(r.text.find(".build/obj/mathlib/src/mathlib/add.o") != std::string::npos,
              "glob must expand to add.o");
    CHECK_MSG(r.text.find(".build/obj/mathlib/src/mathlib/mul.o") != std::string::npos,
              "glob must expand to mul.o");
    CHECK_MSG(r.text.find(".build/obj/demo/app/main.o") != std::string::npos,
              "app glob expands");
    CHECK_MSG(r.text.find(".build/obj/unittest/tests/add_test.o") != std::string::npos,
              "test glob expands");
    // The source paths themselves appear as inputs.
    CHECK_MSG(r.text.find("src/mathlib/add.cpp") != std::string::npos,
              "source files are ninja inputs");
}

static void test_emit_output_paths() {
    std::string root = g_tmp + "/paths";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    CHECK_MSG(r.text.find(".build/bin/demo") != std::string::npos, "app binary path");
    // A glob-src test target expands PER FILE — the binary is named after
    // the source stem (tests/add_test.cpp → add_test), not the target name.
    CHECK_MSG(r.text.find(".build/bin/add_test") != std::string::npos,
              "per-file test binary path (stem-named)");
    CHECK_MSG(r.text.find(".build/bin/unittest") == std::string::npos,
              "the target name is not a binary once its src globs");
    CHECK_MSG(r.text.find(".build/bin/libmathlib.a") != std::string::npos,
              "static lib path (lib<prefix>.a)");
    // Shared variant names differently.
    auto vr = vcpm::manifest::validate(k_manifest_shared, "vcpm.json");
    CHECK(vr.ok);
    auto rs = vcpm::ninja::emit(vr.manifest, gcc_toolchain(), fs::path(root));
    CHECK(rs.ok);
    CHECK_MSG(rs.text.find(".build/bin/libmathlib.so") != std::string::npos,
              "shared lib path");
    CHECK_MSG(rs.text.find("-shared") != std::string::npos, "shared link rule");
}

static void test_emit_propagation_and_link_order() {
    std::string root = g_tmp + "/prop";
    make_fixture(root, k_manifest_static);
    auto r = emit_fixture(k_manifest_static, root, gcc_toolchain());
    CHECK(r.ok);
    // publicIncludeDirs propagates: all three targets compile with -Isrc/mathlib
    // (the lib itself, CMake-PUBLIC semantics, plus both consumers).
    CHECK_MSG(count_occurrences(r.text, "-Isrc/mathlib") >= 3,
              "publicIncludeDirs must reach the lib and both consumers");
    // Link order: objects first, then the dep archive (order is semantic).
    auto pos = r.text.find("build .build/bin/demo: link");
    CHECK_MSG(pos != std::string::npos, "demo link edge exists");
    if (pos != std::string::npos) {
        auto eol = r.text.find('\n', pos);
        std::string line = r.text.substr(pos, eol - pos);
        auto obj = line.find("app/main.o");
        auto archive = line.find("libmathlib.a");
        CHECK_MSG(obj != std::string::npos, "demo links its objects");
        CHECK_MSG(archive != std::string::npos, "demo links the lib archive");
        CHECK_MSG(obj < archive, "objects must precede archives in link order");
    }
    // Default target lists the executables, deterministically ordered.
    auto all_pos = r.text.find("build all: phony");
    CHECK(all_pos != std::string::npos);
    if (all_pos != std::string::npos) {
        auto eol = r.text.find('\n', all_pos);
        std::string line = r.text.substr(all_pos, eol - all_pos);
        auto demo = line.find(".build/bin/demo");
        auto unit = line.find(".build/bin/add_test");
        CHECK_MSG(demo != std::string::npos && unit != std::string::npos && unit < demo,
                  "all lists the stem-named test binary before demo (lexicographic)");
    }
}

static void test_emit_zero_match_glob_is_an_error() {
    std::string root = g_tmp + "/zero";
    make_fixture(root, k_manifest_static);
    auto broken = R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "src": ["ghosts/*.cpp"] } }
})JSON";
    auto r = emit_fixture(broken, root, gcc_toolchain());
    CHECK_MSG(!r.ok, "a glob matching nothing must not silently produce an empty target");
    CHECK_MSG(!r.errors.empty() && r.errors[0].find("ghosts/*.cpp") != std::string::npos,
              "the diagnostic must name the glob");
}

static void test_emit_lib_with_deps_propagates() {
    // THE LAYERED-PROJECT LAW — a lib may declare deps on other libs. The
    // old "libs consume nothing" law was the oversight: a lib could not pull
    // its dep's publicIncludeDirs at compile time, so every layered CMake-
    // style project was unrepresentable. Now the dep's PUBLIC dirs ride the
    // lib's compile edge, and the app that links the chain rides the
    // transitive closure in topological order (the diamond law).
    std::string root = g_tmp + "/libdeps";
    make_fixture(root, k_manifest_static);
    auto manifest = R"JSON({
  "name": "f",
  "std": "c++20",
  "targets": {
    "core": { "type": "lib", "src": ["src/mathlib/*.cpp"],
              "publicIncludeDirs": ["src/mathlib"] },
    "wrapper": { "type": "lib", "src": ["src/mathlib/*.cpp"], "deps": ["core"] },
    "demo": { "type": "app", "src": ["app/*.cpp"], "deps": ["wrapper"] }
  }
})JSON";
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(r.ok, "lib-with-deps must be accepted, got: " +
             [r] {
                 std::string s;
                 for (const auto& e : r.errors) s += e + "; ";
                 return s;
             }());
    if (!r.ok) return;

    // THE TRANSITIVE PUBLIC INCLUDE — the app's compile edge carries core's
    // PUBLIC include dir TWO LEVELS down (demo -> wrapper -> core).
    const size_t mobj = r.text.find("main.o: cxx");
    CHECK_MSG(mobj != std::string::npos, "the demo compile edge must exist");
    if (mobj != std::string::npos) {
        const size_t cf = r.text.find("\n  cppflags =", mobj);
        CHECK_MSG(cf != std::string::npos,
                  "the demo compile edge must carry cppflags");
        if (cf != std::string::npos) {
            const size_t cfe = r.text.find('\n', cf + 1);
            const std::string flags =
                r.text.substr(cf, cfe == std::string::npos ? cfe : cfe - cf);
            CHECK_MSG(flags.find("src/mathlib") != std::string::npos,
                      "the app's edge carries the transitive PUBLIC include "
                      "(two levels down) — got: " + flags);
        }
    }

    // THE LINK LINE IS TOPOLOGICAL — demo rides the closure: libwrapper.a
    // BEFORE libcore.a (wrapper depends on core; the linker scans
    // left-to-right), each archive exactly once.
    const size_t link = r.text.find("build .build/bin/demo: link");
    CHECK_MSG(link != std::string::npos, "the demo link edge must exist");
    if (link != std::string::npos) {
        const size_t e = r.text.find('\n', link);
        const std::string line =
            r.text.substr(link, e == std::string::npos ? e : e - link);
        const size_t pw = line.find("libwrapper.a");
        const size_t pc = line.find("libcore.a");
        CHECK_MSG(pw != std::string::npos && pc != std::string::npos && pw < pc,
                  "the dependent archive precedes the shared dependency on the "
                  "link line — got: " + line);
    }
}

static void test_emit_lib_dep_cycle_is_rejected() {
    // THE LIB GRAPH IS A DAG — a lib->lib dep cycle is unsatisfiable (the
    // link order would be undefined); it dies at generation with a name, not
    // as a ninja link mystery.
    std::string root = g_tmp + "/libcycle";
    make_fixture(root, k_manifest_static);
    auto manifest = R"JSON({
  "name": "f",
  "targets": {
    "a": { "type": "lib", "src": ["src/mathlib/*.cpp"], "deps": ["b"] },
    "b": { "type": "lib", "src": ["src/mathlib/*.cpp"], "deps": ["a"] }
  }
})JSON";
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(!r.ok, "a lib dep cycle must be rejected");
    bool named = false;
    for (const auto& e : r.errors)
        if (e.find("cycle") != std::string::npos) named = true;
    CHECK_MSG(named, "the diagnostic must name the cycle");
}

// ---------------------------------------------------------------------------
// 3. End-to-end: the real ninja, real binaries, real edits
// ---------------------------------------------------------------------------

static void test_e2e_build_and_run_static() {
    std::string root = g_tmp + "/e2e-static";
    make_fixture(root, k_manifest_static);
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "vcpm build must succeed, got " + std::to_string(r.code) + ": " + r.out);
    CHECK_MSG(file_exists(root + "/.build/build.ninja"), "ninja file must be generated");
    CHECK_MSG(file_exists(root + "/.build/bin/demo"), "demo binary must exist");
    CHECK_MSG(file_exists(root + "/.build/bin/add_test"),
              "the per-file test binary (stem-named) must exist");
    CHECK_MSG(file_exists(root + "/.build/bin/libmathlib.a"), "static archive must exist");
    auto demo = run(root + "/.build/bin/demo");
    CHECK_MSG(demo.out.find("demo: add(2,3)=5") != std::string::npos,
              "demo must run and print the sum, got: " + demo.out);
    auto unit = run(root + "/.build/bin/add_test");
    CHECK_MSG(unit.out.find("unittest ok") != std::string::npos,
              "the test binary must pass, got: " + unit.out);
}

static void test_e2e_header_edit_triggers_rebuild() {
    // THE silent-failure class of bug, tested: editing a header must recompile
    // its dependents. Without -MMD/-MF + deps=gcc, ninja says "nothing to do"
    // and ships stale binaries.
    std::string root = g_tmp + "/e2e-depfile";
    make_fixture(root, k_manifest_static);
    auto first = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(first.code == 0, "initial build must succeed: " + first.out);
    long long before = file_mtime(root + "/.build/obj/mathlib/src/mathlib/add.o");
    CHECK(before > 0);
    // Edit the header: it is now different bytes, so the dependent object
    // must be rebuilt. The edit must stay VALID C++ — we are testing ninja's
    // dep tracking, not the compiler's redefinition law. We assert on ninja's
    // own activity: the rebuild output must mention add.o (ninja prints
    // descriptions for edges it runs).
    write_file(root + "/src/mathlib/add.hpp",
               "#pragma once\nint add(int, int);\n// edited: header-tracking proof\n");
    auto second = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(second.code == 0, "rebuild after header edit must succeed: " + second.out);
    CHECK_MSG(second.out.find("add.o") != std::string::npos,
              "editing a header must recompile its dependents (depfile invariant)");
    // And a no-op rebuild does nothing: the invariant works both ways.
    auto third = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(third.code == 0, "no-op rebuild must succeed");
    CHECK_MSG(third.out.find("add.o") == std::string::npos,
              "a clean rebuild must not recompile anything, got: " + third.out);
}

static void test_e2e_glob_expansion_zero_manifest_edits() {
    // The zero-boilerplate claim: drop a new source file in, rebuild, and the
    // generated ninja knows about it. No manifest edit. Ever.
    std::string root = g_tmp + "/e2e-glob";
    make_fixture(root, k_manifest_static);
    auto first = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(first.code == 0, "initial build: " + first.out);
    CHECK_MSG(read_file(root + "/.build/build.ninja").find("pow.o") == std::string::npos,
              "pow.cpp must not exist yet");
    write_file(root + "/src/mathlib/pow.cpp",
               "int pow_checked() { return 1; }\n");
    auto second = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(second.code == 0, "rebuild with new source: " + second.out);
    auto ninja_text = read_file(root + "/.build/build.ninja");
    CHECK_MSG(ninja_text.find(".build/obj/mathlib/src/mathlib/pow.o") != std::string::npos,
              "the regenerated ninja must know about the new source");
    CHECK_MSG(file_exists(root + "/.build/obj/mathlib/src/mathlib/pow.o"),
              "the new object must actually compile");
    // The consumers still run: the archive grew, nothing broke.
    auto unit = run(root + "/.build/bin/add_test");
    CHECK_MSG(unit.out.find("unittest ok") != std::string::npos,
              "tests must still pass after glob growth: " + unit.out);
}

static void test_e2e_shared_lib() {
    std::string root = g_tmp + "/e2e-shared";
    make_fixture(root, k_manifest_shared);
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "shared build must succeed: " + r.out);
    CHECK_MSG(file_exists(root + "/.build/bin/libmathlib.so"), "shared object must exist");
    // Launching needs the loader to find the .so: LD_LIBRARY_PATH is the POSIX
    // answer (rpath/relocation polish is parked; the ledger stays honest).
    auto demo = run("LD_LIBRARY_PATH=" + root + "/.build/bin " + root + "/.build/bin/demo");
    CHECK_MSG(demo.out.find("demo: add(2,3)=5") != std::string::npos,
              "demo linked against the shared lib must run, got: " + demo.out);
}

static void test_e2e_test_verb() {
    std::string root = g_tmp + "/e2e-test";
    make_fixture(root, k_manifest_static);
    auto r = run("cd " + root + " && " + g_vcpm + " test");
    CHECK_MSG(r.code == 0, "vcpm test must succeed: " + r.out);
    CHECK_MSG(r.out.find("unittest ok") != std::string::npos,
              "vcpm test must run the test script, got: " + r.out);
}

static void test_e2e_test_exit_propagates() {
    std::string root = g_tmp + "/e2e-failtest";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "scripts": { "test": "exit 3" }
})JSON");
    auto r = run("cd " + root + " && " + g_vcpm + " test");
    CHECK_MSG(r.code == 3, "vcpm test must propagate the script exit code, got " +
                               std::to_string(r.code));
}

static void test_e2e_test_truncates_to_last_40_lines() {
    // Test logs are truncated to the last 40 lines. Pinned: a script
    // producing 100 lines shows the last 40, plus a truncation marker.
    std::string root = g_tmp + "/e2e-tail";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "scripts": { "test": "i=0; while [ $i -lt 100 ]; do echo line$i; i=$((i+1)); done; exit 0" }
})JSON");
    auto r = run("cd " + root + " && " + g_vcpm + " test");
    CHECK_MSG(r.code == 0, "vcpm test must succeed: " + r.out);
    CHECK_MSG(r.out.find("line99") != std::string::npos, "the last line must be shown");
    CHECK_MSG(r.out.find("line60") != std::string::npos, "line 60 starts the shown window");
    CHECK_MSG(r.out.find("line59") == std::string::npos,
              "line 59 must be truncated away, got: " + r.out);
    CHECK_MSG(r.out.find("truncated") != std::string::npos,
              "truncation must be announced, not silent");
}

static void test_e2e_test_without_script() {
    std::string root = g_tmp + "/e2e-noscript";
    write_file(root + "/vcpm.json", R"JSON({"name": "f"})JSON");
    auto r = run("cd " + root + " && " + g_vcpm + " test");
    CHECK_MSG(r.code != 0, "vcpm test without a test script must fail honestly");
    CHECK_MSG(r.out.find("test") != std::string::npos,
              "the diagnostic must name the missing script, got: " + r.out);
}

static void test_e2e_run_verb() {
    std::string root = g_tmp + "/e2e-run";
    make_fixture(root, k_manifest_static);
    auto r = run("cd " + root + " && " + g_vcpm + " run");
    CHECK_MSG(r.code == 0, "vcpm run must succeed: " + r.out);
    CHECK_MSG(r.out.find("demo: add(2,3)=5") != std::string::npos,
              "vcpm run must execute the start script, got: " + r.out);
}

static void test_e2e_deps_guard_until_v3() {
    // Top-level deps are the vcpkg channel; vcpm install is not wired up
    // yet. Until then, a manifest declaring deps must fail with an honest
    // pointer, not a mystery.
    std::string root = g_tmp + "/e2e-deps";
    write_file(root + "/vcpm.json", R"JSON({
  "name": "f",
  "deps": { "sdl3": "*" }
})JSON");
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code != 0, "build with unimplemented deps must fail honestly");
    CHECK_MSG(r.out.find("install") != std::string::npos,
              "the diagnostic must point at install, got: " + r.out);
}

static void test_e2e_missing_manifest() {
    auto r = run(g_vcpm + " build " + g_tmp + "/nosuch-manifest.json");
    CHECK_MSG(r.code != 0, "build with a missing manifest must fail");
    CHECK_MSG(r.out.find("nosuch-manifest.json") != std::string::npos,
              "the diagnostic must name the file");
}

static void test_cli_help_documents_v2_verbs() {
    auto r = run(g_vcpm + " --help");
    CHECK_EQ(r.code, 0);
    for (const char* verb : {"validate", "build", "test", "run"}) {
        CHECK_MSG(r.out.find(verb) != std::string::npos,
                  std::string("help must document the ") + verb + " verb");
    }
}

// ---------------------------------------------------------------------------
// lang: the source-language override — the CMake `set_source_files_properties
// (... LANGUAGE CXX)` equivalent. Aseprite compiles its vendored lua as C++ so
// longjmp errors unwind as exceptions; those .c sources must ride the C++
// channel (tc.cxx), not the C channel. Default (absent) stays extension-based:
// .c -> cc, everything else -> cxx.
// ---------------------------------------------------------------------------

static void test_schema_lang_domain() {
    auto ok_cxx = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "clib": { "type": "lib", "lang": "cxx", "src": ["x.c"] } }
})JSON", "vcpm.json");
    CHECK_MSG(ok_cxx.ok, "lang:\"cxx\" must be accepted");

    auto ok_c = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "clib": { "type": "lib", "lang": "c", "src": ["x.c"] } }
})JSON", "vcpm.json");
    CHECK_MSG(ok_c.ok, "lang:\"c\" must be accepted");

    auto bad = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "clib": { "type": "lib", "lang": "rust", "src": ["x.c"] } }
})JSON", "vcpm.json");
    CHECK_MSG(!bad.ok, "lang:\"rust\" is outside the domain");
    CHECK_MSG(message_contains(bad.errors, "lang"),
              "diagnostic must name the lang field");

    auto not_string = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "clib": { "type": "lib", "lang": 7, "src": ["x.c"] } }
})JSON", "vcpm.json");
    CHECK_MSG(!not_string.ok, "lang must be a string");
}

static void test_emit_c_rides_cc_by_default() {
    // Baseline regression: no lang -> .c rides the C channel (cc). The
    // extension picks the compiler, not a hope.
    std::string root = g_tmp + "/lang-default";
    std::string manifest = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "clib": { "type": "lib", "src": ["src/clib/*.c"] },
    "demo": { "type": "app", "src": ["app/*.cpp"], "deps": ["clib"] }
  }
})JSON";
    write_file(root + "/src/clib/thing.c", "int thing(int x) { return x; }\n");
    write_file(root + "/app/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/vcpm.json", manifest);
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(r.ok, "baseline manifest must emit");
    CHECK_MSG(r.text.find(": cc src/clib/thing.c") != std::string::npos,
              "without lang, .c sources ride the cc rule");
}

static void test_emit_lang_cxx_routes_c_to_cxx_channel() {
    // lang:"cxx" -> the .c source rides the C++ channel (cxx rule), so it is
    // compiled by tc.cxx (g++) with C++ linkage — mangled symbols, exception
    // unwinding. This is the LANGUAGE CXX equivalent.
    std::string root = g_tmp + "/lang-cxx";
    std::string manifest = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "clib": { "type": "lib", "lang": "cxx", "src": ["src/clib/*.c"] },
    "demo": { "type": "app", "src": ["app/*.cpp"], "deps": ["clib"] }
  }
})JSON";
    write_file(root + "/src/clib/thing.c", "int thing(int x) { return x; }\n");
    write_file(root + "/app/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/vcpm.json", manifest);
    auto r = emit_fixture(manifest, root, gcc_toolchain());
    CHECK_MSG(r.ok, "lang:cxx manifest must emit");
    CHECK_MSG(r.text.find(": cxx src/clib/thing.c") != std::string::npos,
              "lang:cxx must route .c sources through the cxx rule");
    CHECK_MSG(r.text.find(": cc src/clib/thing.c") == std::string::npos,
              "lang:cxx must NOT route .c sources through the cc rule");
}

// ---------------------------------------------------------------------------
// THE FRAMEWORKS MERGE CHANNEL — the systemLibs precedent on Apple's link
// concept. The parse law (closed shape, arrays of strings) and the emitter
// law (-framework on link edges, outermost after systemLibs; msvc dies).
// The fold itself rides merge_when_blocks' systemLibs loop — one code path,
// pinned by the when-fold suites; here the emitter's input is the FOLDED
// model (frameworks set on the target), which is what emit() consumes.
// ---------------------------------------------------------------------------

static void test_schema_when_frameworks_shape() {
    auto ok = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "src": ["a.cpp"],
    "when": [ { "os": ["macos"], "frameworks": ["AppKit"] } ] } }
})JSON", "vcpm.json");
    CHECK_MSG(ok.ok, "when-block frameworks must be accepted");

    auto not_array = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "src": ["a.cpp"],
    "when": [ { "os": ["macos"], "frameworks": "AppKit" } ] } }
})JSON", "vcpm.json");
    CHECK_MSG(!not_array.ok, "frameworks must be an array of strings");
    CHECK_MSG(message_contains(not_array.errors, "frameworks"),
              "diagnostic must name the frameworks field");

    auto not_string = vcpm::manifest::validate(R"JSON({
  "name": "f",
  "targets": { "demo": { "type": "app", "src": ["a.cpp"],
    "when": [ { "os": ["macos"], "frameworks": [7] } ] } }
})JSON", "vcpm.json");
    CHECK_MSG(!not_string.ok, "frameworks entries must be strings");
}

static void test_emit_frameworks_ride_link_edges() {
    // The folded model: an app carrying frameworks + systemLibs. The
    // emission law: -framework rides the SAME outermost layer as systemLibs,
    // AFTER it (declaration order within the channel is the wire's truth).
    std::string root = g_tmp + "/fw-link";
    std::string manifest = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": { "demo": { "type": "app", "src": ["app/*.cpp"] } }
})JSON";
    write_file(root + "/app/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/vcpm.json", manifest);
    auto vr = vcpm::manifest::validate(manifest, "vcpm.json");
    CHECK(vr.ok);
    vr.manifest.targets[0].system_libs = {"foo"};
    vr.manifest.targets[0].frameworks = {"AppKit", "CoreGraphics"};
    auto r = vcpm::ninja::emit(vr.manifest, gcc_toolchain(),
                               fs::path(root));
    CHECK_MSG(r.ok, "frameworks manifest must emit");
    CHECK_MSG(r.text.find(" -framework AppKit") != std::string::npos,
              "frameworks must ride the link edge as -framework");
    CHECK_MSG(r.text.find(" -framework CoreGraphics") != std::string::npos,
              "every declared framework rides the link edge");
    CHECK_MSG(r.text.find(" -lfoo -framework AppKit") != std::string::npos,
              "frameworks ride OUTERMOST, after systemLibs (the order law)");

    // The shared-lib edge carries them too (solink obeys the same law).
    std::string root2 = g_tmp + "/fw-solink";
    std::string manifest2 = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": { "fwlib": { "type": "lib", "linkage": "shared",
                          "src": ["src/*.cpp"] } }
})JSON";
    write_file(root2 + "/src/lib.cpp", "int fw() { return 1; }\n");
    write_file(root2 + "/vcpm.json", manifest2);
    auto vr2 = vcpm::manifest::validate(manifest2, "vcpm.json");
    CHECK(vr2.ok);
    vr2.manifest.targets[0].frameworks = {"AppKit"};
    auto r2 = vcpm::ninja::emit(vr2.manifest, gcc_toolchain(),
                                fs::path(root2));
    CHECK_MSG(r2.ok, "shared-lib frameworks manifest must emit");
    CHECK_MSG(r2.text.find(" -framework AppKit") != std::string::npos,
              "solink edges must carry -framework too");
}

static void test_emit_frameworks_msvc_dies() {
    // frameworks are an Apple-platform link concept — an msvc target
    // carrying them dies at generation with a named diagnostic (the honest
    // death law, the nasm-on-non-x86 precedent), never a silent drop.
    std::string root = g_tmp + "/fw-msvc";
    std::string manifest = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": { "demo": { "type": "app", "src": ["app/*.cpp"] } }
})JSON";
    write_file(root + "/app/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/vcpm.json", manifest);
    auto vr = vcpm::manifest::validate(manifest, "vcpm.json");
    CHECK(vr.ok);
    vr.manifest.targets[0].frameworks = {"AppKit"};
    auto r = vcpm::ninja::emit(vr.manifest,
                               vcpm::ninja::toolchain{"msvc", "", "cl.exe",
                                                      "lib.exe"},
                               fs::path(root));
    CHECK_MSG(!r.ok, "msvc target carrying frameworks must die at emit");
    bool named = false;
    for (const auto& e : r.errors)
        if (e.find("frameworks") != std::string::npos) named = true;
    CHECK_MSG(named, "the msvc death must name the frameworks field");
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // E2E tests cd into fixture dirs; a relative binary path would die
        // there. Canonicalize once, here, so every run() sees an absolute path.
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_gcc = "g++"; // the box's probe result; pure-emit tests pin gcc-family text
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_ninja");

    // 1. schema
    test_schema_accepts_v2_manifest();
    test_schema_src_must_be_array_of_strings();
    test_schema_deps_must_be_array_of_strings();
    test_schema_deps_must_name_lib_targets();
    test_schema_linkage_domain();
    test_schema_std_domain();
    test_schema_optimize_range();
    test_schema_still_rejects_unknown_fields();
    test_schema_lang_domain();
    test_schema_when_frameworks_shape();

    // 2. emitter (pure)
    test_emit_deterministic();
    test_emit_header_and_rules();
    test_emit_depfile_invariant();
    test_emit_link_trace_depfile();
    test_emit_semantic_flags();
    test_emit_semantic_flags_msvc_family();
    test_emit_globs_expand();
    test_emit_output_paths();
    test_emit_propagation_and_link_order();
    test_emit_zero_match_glob_is_an_error();
    test_emit_lib_with_deps_propagates();
    test_emit_lib_dep_cycle_is_rejected();
    test_emit_c_rides_cc_by_default();
    test_emit_lang_cxx_routes_c_to_cxx_channel();
    test_emit_frameworks_ride_link_edges();
    test_emit_frameworks_msvc_dies();

    // 3. end-to-end
    test_e2e_build_and_run_static();
    test_e2e_header_edit_triggers_rebuild();
    test_e2e_glob_expansion_zero_manifest_edits();
    test_e2e_shared_lib();
    test_e2e_test_verb();
    test_e2e_test_exit_propagates();
    test_e2e_test_truncates_to_last_40_lines();
    test_e2e_test_without_script();
    test_e2e_run_verb();
    test_e2e_deps_guard_until_v3();
    test_e2e_missing_manifest();
    test_cli_help_documents_v2_verbs();

    std::filesystem::remove_all(g_tmp);
    return harness::summary("test_ninja");
}