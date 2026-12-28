// tests/test_exports.cpp — TARGET SYMBOL EXPORT CONTROL.
//
// The dogfood (PVR_PSP2) proved the need: shared libs and console PRX
// modules linked with --whole-archive export EVERY STB_GLOBAL symbol in
// the link closure — internal helpers, static runtime stubs (memcpy),
// bridge entry points — into the public ABI. The gt builds clamp this
// with hand-injected version scripts; forcing vcpm authors to inject
// raw -Wl,--version-script / /DEF: flags through ldflags would violate
// semantics-in-flags-out AND duplicate symbol lists across platforms.
// This suite gives the target its OWN "exports" allowlist.
//
// The laws pinned here, each a claim the implementation must honor:
//   1. THE CLOSED SCHEMA — "exports" is an array of non-empty linker
//      identifiers ([A-Za-z_][A-Za-z0-9_$]*). Non-array, empty string,
//      non-string element, and injection ("foo; local: *") all die at
//      parse naming the offender. Duplicates are LEGAL at parse (the
//      emitter sorts + dedups — the determinism law).
//   2. THE JURISDICTION LAW — exports on app/test/custom dies at parse
//      naming the target and the member (the src/asmFlags/optimize
//      precedent: exclusion is structural, not policed). On a STATIC
//      lib it is accepted and structurally inert (no solink edge exists
//      — the systemLibs precedent).
//   3. THE GRAPH + CONTENT-DIFF ORACLE — a shared lib with exports emits
//      <build_dir>/exports/<target>.ver (sorted global: entries +
//      local: *;), wires -Wl,--version-script,... onto the solink ldflags
//      AND an order-only dep on the solink edge (the .gch law:
//      ordering without $in pollution), and preserves the .ver mtime
//      across a no-op rebuild (the 0ms law: unchanged bytes never
//      touch mtime).
//   4. THE DYNAMIC SYMBOL ORACLE — the .so's nm -D --defined-only lists
//      the declared symbol and NEITHER an undeclared global helper NOR a
//      static-archive symbol pulled in from an external dep. The control
//      (no exports) leaks all three — the oracle is not vacuous.
//   5. THE WHEN-MERGE LAW — a matching when block's exports fold into
//      the target's allowlist (the defines/systemLibs/asmFlags merge
//      precedent); a non-matching block's do not.
//   6. THE BOOTSTRAP SYNC GATE — this suite rides `make check` (the
//      bootstrap law: registered in the root Makefile's all + check).
//
// Magic numbers are evidence: every literal below is a claim.

#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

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

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v22exports-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

// The manifest-level die: !ok AND some diagnostic names "exports" (the
// offender is named, not merely counted — the closed-schema law).
static bool dies_naming_exports(const std::string& manifest_text) {
    auto vr = vcpm::manifest::validate(manifest_text, "vcpm.json");
    if (vr.ok) return false;
    for (const auto& e : vr.errors)
        if (contains(e.message, "exports")) return true;
    return false;
}

// ---------------------------------------------------------------------------
// 1. the closed schema: shape deaths + the jurisdiction law
// ---------------------------------------------------------------------------

static void test_parse_deaths() {
    // non-array "exports"
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","linkage":"shared","src":["x.cpp"],"exports":"api_init"}}})JSON"),
              "non-array \"exports\" must die naming the field");
    // empty string element
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","linkage":"shared","src":["x.cpp"],"exports":[""]}}})JSON"),
              "empty-string element must die");
    // non-string element
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","linkage":"shared","src":["x.cpp"],"exports":[42]}}})JSON"),
              "non-string element must die");
    // version-script injection: "foo; local: *" is not an identifier
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","linkage":"shared","src":["x.cpp"],"exports":["foo; local: *"]}}})JSON"),
              "whitespace/semicolon injection must die");
    // the jurisdiction law: app / test / custom
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"app","src":["x.cpp"],"exports":["api_init"]}}})JSON"),
              "exports on an app target must die");
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"test","src":["x.cpp"],"exports":["api_init"]}}})JSON"),
              "exports on a test target must die");
    CHECK_MSG(dies_naming_exports(
                  R"JSON({"name":"f","targets":{"t":{"type":"custom","cmd":"true","outputs":["o"],"exports":["api_init"]}}})JSON"),
              "exports on a custom target must die");
    // the positive side: a shared lib with a legal list validates, and
    // duplicates are legal at parse (the emitter dedups, not the parser)
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"lib","linkage":"shared","src":["x.cpp"],"exports":["b","a","b"]}}})JSON",
                  "vcpm.json")
                  .ok,
              "a legal exports list (with a duplicate) must validate");
    // the CLI surface: `vcpm validate` dies the same death
    {
        std::string root = make_tmpdir();
        write_file(root + "/vcpm.json",
                   R"JSON({"name":"f","targets":{"t":{"type":"app","src":["x.cpp"],"exports":["api_init"]}}})JSON");
        auto r = run("cd '" + root + "' && '" + g_vcpm + "' validate vcpm.json");
        CHECK_MSG(r.code != 0 && contains(r.out, "exports"),
                  "vcpm validate must die naming the offender, got: " + r.out);
        fs::remove_all(root);
    }
}

// ---------------------------------------------------------------------------
// 2. the static-lib structural exclusion: accepted, inert, no artifact
// ---------------------------------------------------------------------------

static void test_static_lib_inert() {
    std::string root = make_tmpdir();
    write_file(root + "/src/a.cpp", "int f() { return 1; }\n");
    write_file(root + "/vcpm.json",
               R"JSON({
  "name": "exportfixture",
  "std": "c++20",
  "targets": {
    "staticlib": { "type": "lib", "src": ["src/a.cpp"], "exports": ["f"] }
  }
})JSON");
    auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "a static lib with exports must build, got: " + b.out);
    CHECK_MSG(!file_exists(root + "/.build/exports/staticlib.ver"),
              "a static lib must NOT emit an export map (structural exclusion)");
    std::string ninja_text = read_file(root + "/.build/build.ninja");
    CHECK_MSG(!contains(ninja_text, "--version-script"),
              "a static lib's build.ninja must carry no version-script flag");
    CHECK_MSG(!contains(ninja_text, "exports/"),
              "a static lib's build.ninja must reference no exports dir");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 3. the graph + content-diff oracle (shared lib)
// ---------------------------------------------------------------------------

static void test_shared_graph_and_content_diff() {
    std::string root = make_tmpdir();
    // The exported pair must be DEFINED and unmangled: ld64's
    // exported_symbols_list dies on undefined entries ("initial-undefines"),
    // and its names are C names — extern "C" is the honest fixture.
    write_file(root + "/src/a.cpp",
               "extern \"C\" int api_init(void) { return 1; }\n"
               "extern \"C\" int api_run(void) { return 42; }\n");
    // declared UNSORTED and with a duplicate — the emitter must sort + dedup
    write_file(root + "/vcpm.json",
               R"JSON({
  "name": "exportfixture",
  "std": "c++20",
  "targets": {
    "shlib": {
      "type": "lib",
      "linkage": "shared",
      "src": ["src/a.cpp"],
      "exports": ["api_run", "api_init", "api_run"]
    }
  }
})JSON");
    auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the shared-lib manifest must build, got: " + b.out);

    // The map: sorted + deduped, in the platform's own dialect (the
    // extension IS the platform's word — export_map_ext's law).
#if defined(__APPLE__)
    const std::string map_path = root + "/.build/exports/shlib.exp";
    CHECK_MSG(file_exists(map_path),
              "the shared lib must emit <build>/exports/<target>.exp");
    const std::string map = read_file(map_path);
    const std::string expect_map = "_api_init\n_api_run\n";
    CHECK_MSG(map == expect_map,
              "the .exp must be sorted+deduped _sym lines — got:\n" + map);
#else
    const std::string map_path = root + "/.build/exports/shlib.ver";
    CHECK_MSG(file_exists(map_path),
              "the shared lib must emit <build>/exports/<target>.ver");
    const std::string map = read_file(map_path);
    const std::string expect_map =
        "{\n"
        "  global:\n"
        "    api_init;\n"
        "    api_run;\n"
        "  local:\n"
        "    *;\n"
        "};\n";
    CHECK_MSG(map == expect_map,
              "the .ver must be sorted+deduped global entries + local: *; — got:\n" + map);
#endif

    // the ninja wiring: the flag on solink ldflags + the order-only edge
    std::string ninja_text = read_file(root + "/.build/build.ninja");
#if defined(__APPLE__)
    CHECK_MSG(contains(ninja_text, "-Wl,-exported_symbols_list,.build/exports/shlib.exp"),
              "the solink edge must carry -Wl,-exported_symbols_list,<path>, got:\n" + ninja_text);
    // order-only: the map rides "||" on the solink build line, NOT $in
    // (the .gch law: ordering without input pollution)
    CHECK_MSG(contains(ninja_text, "|| .build/exports/shlib.exp"),
              "the solink edge must order-only depend on the map");
#else
    CHECK_MSG(contains(ninja_text, "-Wl,--version-script,.build/exports/shlib.ver"),
              "the solink edge must carry -Wl,--version-script,<path>, got:\n" + ninja_text);
    // order-only: the .ver rides "||" on the solink build line, NOT $in
    // (the .gch law: ordering without input pollution)
    CHECK_MSG(contains(ninja_text, "|| .build/exports/shlib.ver"),
              "the solink edge must order-only depend on the .ver");
#endif

    // the 0ms law: a no-op rebuild preserves the map's mtime (guarded: if
    // the build died, the file_exists CHECK above already recorded it —
    // a stat on a missing file would crash the suite, not fail it)
    if (file_exists(map_path)) {
        const auto before = fs::last_write_time(map_path);
        auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
        CHECK_MSG(b2.code == 0, "the no-op rebuild must succeed, got: " + b2.out);
        CHECK_MSG(fs::last_write_time(map_path) == before,
                  "the map mtime must survive a no-op rebuild (content-diff write)");
    }
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 4. the dynamic symbol oracle (nm -D) + the vacuity control
// ---------------------------------------------------------------------------

static void test_dynamic_symbol_oracle() {
    // Fabricate the vcpkg channel's installed tree by hand (the test_v3
    // pattern, minus the shim): a real .pc + a real static archive. The
    // shared lib PULLS leaked_stub from the archive by reference — the
    // leak class the dogfood sees with --whole-archive (vcpm's lib
    // targets cannot declare deps — the law — so the external-dep
    // channel is the honest archive carrier; the demotion law is the
    // same: an undeclared STB_GLOBAL dies to local visibility).
    std::string root = make_tmpdir();
    const std::string triplet_root = root + "/.dependencies/installed/x64-linux";
    write_file(triplet_root + "/include/placeholder.h", "#pragma once\n");
    // the .pc FIRST — its write creates lib/pkgconfig, so the archive's
    // destination directory exists when ar runs (ar will not mkdir)
    write_file(triplet_root + "/lib/pkgconfig/fakelib.pc",
               "prefix=" + triplet_root + "\n"
               "Name: fakelib\n"
               "Description: fake dependency for the export oracle\n"
               "Version: 1.0.0\n"
               "Cflags: -I${prefix}/include\n"
               "Libs: -L${prefix}/lib -lfakelib\n");
    {
        std::string src = root + "/leaked_stub.c";
        write_file(src, "int leaked_stub(void) { return 7; }\n");
        auto r = run("gcc -c '" + src + "' -o '" + root + "/leaked_stub.o' && "
                     "ar rcs '" + triplet_root + "/lib/libfakelib.a' '" + root + "/leaked_stub.o' && "
                     "rm -f '" + root + "/leaked_stub.o' '" + src + "'");
        CHECK_MSG(r.code == 0, "the fixture archive must build, got: " + r.out);
    }

    // the shared lib: exported_fn (declared), hidden_fn (global, undeclared),
    // pulled-from-archive leaked_stub
    write_file(root + "/src/shlib.cpp",
               "extern \"C\" int leaked_stub(void);\n"
               "extern \"C\" int exported_fn(void) { return leaked_stub(); }\n"
               "extern \"C\" int hidden_fn(void) { return 42; }\n");
    write_file(root + "/vcpm.json",
               R"JSON({
  "name": "exportfixture",
  "std": "c++20",
  "deps": { "fakelib": "*" },
  "targets": {
    "shlib": {
      "type": "lib",
      "linkage": "shared",
      "src": ["src/shlib.cpp"],
      "exports": ["exported_fn"]
    }
  }
})JSON");
    auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the oracle manifest must build, got: " + b.out);
    const std::string so = root + "/.build/bin/libshlib.so";
    CHECK_MSG(file_exists(so), "the shared lib must exist");

    // The oracle's word rides the platform: Mach-O has no dynamic symbol
    // table for `nm -D` to read — `nm -gU` (defined externals) is its own
    // dialect of the same claim.
#if defined(__APPLE__)
    const std::string nm_cmd = "nm -gU";
#else
    const std::string nm_cmd = "nm -D --defined-only";
#endif
    auto nm = run(nm_cmd + " '" + so + "'");
    CHECK_MSG(nm.code == 0, "the symbol oracle must run, got: " + nm.out);
    CHECK_MSG(contains(nm.out, "exported_fn"),
              "the declared symbol MUST be exported, got:\n" + nm.out);
    CHECK_MSG(!contains(nm.out, "hidden_fn"),
              "an undeclared global helper MUST be demoted, got:\n" + nm.out);
    CHECK_MSG(!contains(nm.out, "leaked_stub"),
              "an archive-pulled symbol MUST be demoted, got:\n" + nm.out);

    // THE CONTROL (the vacuity guard): the same lib WITHOUT "exports"
    // leaks all three — the oracle measures, it does not hope.
    write_file(root + "/vcpm.json",
               R"JSON({
  "name": "exportfixture",
  "std": "c++20",
  "deps": { "fakelib": "*" },
  "targets": {
    "shlib": {
      "type": "lib",
      "linkage": "shared",
      "src": ["src/shlib.cpp"]
    }
  }
})JSON");
    auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b2.code == 0, "the control manifest must build, got: " + b2.out);
    auto nm2 = run(nm_cmd + " '" + so + "'");
    CHECK_MSG(contains(nm2.out, "exported_fn") &&
                  contains(nm2.out, "hidden_fn") &&
                  contains(nm2.out, "leaked_stub"),
              "the control (no exports) must leak all three — got:\n" + nm2.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 5. the when-merge law
// ---------------------------------------------------------------------------

static void test_when_merge() {
    std::string root = make_tmpdir();
    // The merged pair must be DEFINED and unmangled — ld64's
    // exported_symbols_list dies on undefined entries.
    write_file(root + "/src/a.cpp",
               "extern \"C\" int base_sym(void) { return 1; }\n"
               "extern \"C\" int extra_sym(void) { return 2; }\n");
    // The matching block rides the HOST's own os word (uname's own answer
    // — vcpm's predicate axis); a hardcoded "linux" folds NOTHING on a Mac.
    write_file(root + "/vcpm.json",
               std::string(R"JSON({
  "name": "exportfixture",
  "std": "c++20",
  "targets": {
    "shlib": {
      "type": "lib",
      "linkage": "shared",
      "src": ["src/a.cpp"],
      "exports": ["base_sym"],
      "when": [
        { "os": [")JSON") + harness::host_os_word() +
               R"JSON("],  "exports": ["extra_sym"] },
        { "os": ["plan9"],  "exports": ["never_sym"] }
      ]
    }
  }
})JSON");
    auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the when-merge manifest must build, got: " + b.out);
#if defined(__APPLE__)
    const std::string ver = read_file(root + "/.build/exports/shlib.exp");
    CHECK_MSG(contains(ver, "_base_sym"), "the target's own exports must ride");
    CHECK_MSG(contains(ver, "_extra_sym"),
              "a matching when block's exports must fold in, got:\n" + ver);
    CHECK_MSG(!contains(ver, "never_sym"),
              "a non-matching when block's exports must NOT fold in, got:\n" + ver);
#else
    const std::string ver = read_file(root + "/.build/exports/shlib.ver");
    CHECK_MSG(contains(ver, "base_sym;"), "the target's own exports must ride");
    CHECK_MSG(contains(ver, "extra_sym;"),
              "a matching when block's exports must fold in, got:\n" + ver);
    CHECK_MSG(!contains(ver, "never_sym"),
              "a non-matching when block's exports must NOT fold in, got:\n" + ver);
#endif
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom, test_library_interop.cpp).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_parse_deaths();
    test_static_lib_inert();
    test_shared_graph_and_content_diff();
    test_dynamic_symbol_oracle();
    test_when_merge();
    return harness::summary("test_exports");
}