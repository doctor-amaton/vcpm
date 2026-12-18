// tests/test_adoption.cpp — the adoption story.
//
// THE CMAKE BRIDGE (the adoption headline): a deps path/git entry
// pointing at a legacy CMake-only library — CMakeLists.txt, NO vcpm.json —
// is consumed through a BLACK-BOX out-of-tree build: cmake configure +
// build + install into .dependencies/ext-cmake/<pkg>/, then the installed
// tree rides every compile+link edge. CMakeLists.txt is NEVER parsed; the
// dep is isolated completely from the root build.ninja DAG.
//
// `vcpm init` : the zero-friction scaffold — vcpm.json (app or
// --lib) + src/main.cpp + tests/test_smoke.cpp + .clangd (CompilationDatabase:
// .build). The scaffold builds, runs, and tests out of the box; a second
// init refuses; the flags are mutually exclusive.
//
// The two consumption channels (the spec's own words): pkg-config WHEN the
// install tree emits a .pc (the dep's own flags, verbatim), static-archive
// DISCOVERY otherwise (-I<install>/include + -L<install>/lib + -l per
// lib*.a, sorted — determinism is a law). A dep with NEITHER manifest dies
// the OLD honest death — the bridge did not soften it. A cmake failure dies
// with the captured log verbatim (the debug gold). An install tree with no
// static archive dies naming the gap — shared/header-only consumption
// awaits a failing test demanding it (the schema-sprawl law).
//
// Magic numbers are evidence: every literal below is a claim.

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
    // pclose RETURNS the wait status — the ECHILD trap stays dead here.
    int st = pclose(p);
    int code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    return {code, out};
}

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

static void write_file(const std::string& path, const std::string& content) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
}

// ---------------------------------------------------------------------------
// 1. THE BRIDGE, HAPPY PATH — a CMake-only static-lib dep links into an app
// ---------------------------------------------------------------------------

static void test_cmake_bridge_happy() {
    // The probe law: cmake decides (the same have_command gate the bridge
    // rides — a box without cmake cannot pin this path).
    if (run("command -v cmake").code != 0) {
        std::printf("SKIP test_cmake_bridge_happy: cmake not on PATH\n");
        return;
    }
    const std::string root = "/tmp/vcpm-v18-bridge/proj";
    const std::string dep = "/tmp/vcpm-v18-bridge/extlib";
    fs::remove_all("/tmp/vcpm-v18-bridge");
    unsetenv("VCPM_TARGET"); // hermetic

    // The legacy dep: CMakeLists.txt, a static lib, an installed header.
    // NO vcpm.json — the black-box shape the bridge exists for.
    write_file(dep + "/CMakeLists.txt", R"CMAKE(cmake_minimum_required(VERSION 3.16)
project(extlib CXX)
add_library(extlib STATIC src/ext.cpp)
target_include_directories(extlib PUBLIC include)
install(TARGETS extlib ARCHIVE DESTINATION lib)
install(DIRECTORY include/ DESTINATION include)
)CMAKE");
    write_file(dep + "/include/ext.h", "#pragma once\nint ext_greet();\n");
    write_file(dep + "/src/ext.cpp",
               "#include \"ext.h\"\nint ext_greet() { return 42; }\n");

    // The adopter: a plain vcpm app declaring the dep by path. The include
    // resolves through the bridge's -I; the archive through its -l.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "adopter",
  "std": "c++20",
  "targets": { "app": { "type": "app", "src": ["src/main.cpp"] } },
  "deps": { "ext": { "path": "../extlib" } }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
#include <ext.h>
int main() { std::printf("ext says %d\n", ext_greet()); return 0; }
)CPP");

    // t1: the build succeeds — the bridge builds the dep out-of-tree, the
    // app compiles against the installed header, links the installed archive.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the cmake bridge builds the dep and the app links — got: " +
                  trim(b.out));

    // t2: the out-of-tree landing exists (the spec's own path).
    CHECK_MSG(fs::exists(root + "/.dependencies/ext-cmake/ext/build/CMakeCache.txt"),
              "the dep lands out-of-tree at .dependencies/ext-cmake/ext/build/");

    // t3: the install tree carries the archive (consumption truth).
    CHECK_MSG(
        fs::exists(root + "/.dependencies/ext-cmake/ext/install/lib/libextlib.a"),
        "the install tree carries libextlib.a");

    // t4: the binary runs — the include resolved, the archive linked, the
    // value came across (the whole point of the bridge).
    const auto r = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "ext says 42"),
              "the bridged binary runs — got: " + trim(r.out));

    // t5: the graph carries the install tree (the consumption wire is the
    // installed tree, not the source tree — black-box isolation pinned).
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "ext-cmake/ext/install/include"),
              "the graph rides the INSTALL tree's include dir");

    fs::remove_all("/tmp/vcpm-v18-bridge");
}

// ---------------------------------------------------------------------------
// 2. THE PKG-CONFIG CHANNEL — a dep that emits a .pc rides its OWN flags
// ---------------------------------------------------------------------------

static void test_cmake_bridge_pc_channel() {
    if (run("command -v cmake").code != 0) {
        std::printf("SKIP test_cmake_bridge_pc_channel: cmake not on PATH\n");
        return;
    }
    const std::string root = "/tmp/vcpm-v18-pc/proj";
    const std::string dep = "/tmp/vcpm-v18-pc/pcdep";
    fs::remove_all("/tmp/vcpm-v18-pc");
    unsetenv("VCPM_TARGET");

    // The dep installs a .pc NEXT to its archive: the pkg-config channel
    // (the spec's first channel) — the dep's own flags ride verbatim.
    write_file(dep + "/CMakeLists.txt", R"CMAKE(cmake_minimum_required(VERSION 3.16)
project(pcdep CXX)
add_library(pcdep STATIC src/pcdep.cpp)
target_include_directories(pcdep PUBLIC include)
install(TARGETS pcdep ARCHIVE DESTINATION lib)
install(DIRECTORY include/ DESTINATION include)
configure_file(pcdep.pc.in ${CMAKE_CURRENT_BINARY_DIR}/pcdep.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/pcdep.pc DESTINATION lib/pkgconfig)
)CMAKE");
    // The standard pkg-config idiom: prefix baked at configure time (@ONLY
    // leaves ${prefix} for pkg-config itself — the same shape CMake's own
    // pkg-config support writes).
    write_file(dep + "/pcdep.pc.in", R"PC(Name: pcdep
Description: bridge test pc dep
Version: 1.0
prefix=@CMAKE_INSTALL_PREFIX@
Cflags: -I${prefix}/include
Libs: -L${prefix}/lib -lpcdep
)PC");
    write_file(dep + "/include/pcdep.h", "#pragma once\nint pcdep_value();\n");
    write_file(dep + "/src/pcdep.cpp",
               "#include \"pcdep.h\"\nint pcdep_value() { return 7; }\n");

    write_file(root + "/vcpm.json", R"JSON({
  "name": "adopter-pc",
  "std": "c++20",
  "targets": { "app": { "type": "app", "src": ["src/main.cpp"] } },
  "deps": { "pcdep": { "path": "../pcdep" } }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
#include <pcdep.h>
int main() { std::printf("pc says %d\n", pcdep_value()); return 0; }
)CPP");

    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the pc-channel build succeeds — got: " + trim(b.out));

    // The graph carries the dep's OWN -l from its .pc (verbatim ride).
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "-lpcdep"),
              "the graph rides the dep's pkg-config -l flag");

    const auto r = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "pc says 7"),
              "the pc-channel binary runs — got: " + trim(r.out));

    fs::remove_all("/tmp/vcpm-v18-pc");
}

// ---------------------------------------------------------------------------
// 3. THE HONEST DEATHS — every failure mode names itself
// ---------------------------------------------------------------------------

static void test_cmake_bridge_honest_deaths() {
    if (run("command -v cmake").code != 0) {
        std::printf("SKIP test_cmake_bridge_honest_deaths: cmake not on PATH\n");
        return;
    }
    const std::string root = "/tmp/vcpm-v18-deaths/proj";
    fs::remove_all("/tmp/vcpm-v18-deaths");
    unsetenv("VCPM_TARGET");

    // (a) THE OLD LAW IS INTACT: a dep with NEITHER manifest dies the old
    // honest death — the bridge did not soften it (the src-law posture).
    fs::create_directories("/tmp/vcpm-v18-deaths/ghost");
    write_file(root + "/vcpm.json", R"JSON({
  "name": "deaths",
  "std": "c++20",
  "targets": { "app": { "type": "app", "src": ["src/main.cpp"] } },
  "deps": { "ghost": { "path": "../ghost" } }
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");
    const auto a = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(a.code != 0 && contains(a.out, "no vcpm.json"),
              "a dep with neither manifest dies the old death — got: " +
                  trim(a.out));

    // (b) A CMAKE FAILURE DIES WITH THE CAPTURED LOG (the debug gold —
    // recorded shim at PATH head, the honest-oracle idiom).
    write_file("/tmp/vcpm-v18-deaths/shim/cmake",
               "#!/bin/sh\necho 'shim: deliberate configure failure'\nexit 1\n");
    std::system("chmod +x '/tmp/vcpm-v18-deaths/shim/cmake'");
    write_file("/tmp/vcpm-v18-deaths/shimdep/CMakeLists.txt",
               "cmake_minimum_required(VERSION 3.16)\nproject(shimdep CXX)\n");
    write_file(root + "/vcpm.json", R"JSON({
  "name": "deaths",
  "std": "c++20",
  "targets": { "app": { "type": "app", "src": ["src/main.cpp"] } },
  "deps": { "shimdep": { "path": "../shimdep" } }
})JSON");
    const auto b = run("cd '" + root + "' && PATH='/tmp/vcpm-v18-deaths/shim':$PATH '" +
                       g_vcpm + "' build");
    CHECK_MSG(b.code != 0 &&
                  contains(b.out, "deliberate configure failure"),
              "a cmake failure dies with the captured log — got: " +
                  trim(b.out));

    // (c) NO STATIC ARCHIVE DIES NAMING THE GAP (shared/header-only
    // consumption awaits a failing test demanding it).
    write_file("/tmp/vcpm-v18-deaths/hdronly/CMakeLists.txt",
               "cmake_minimum_required(VERSION 3.16)\n"
               "project(hdronly CXX)\n"
               "install(DIRECTORY include/ DESTINATION include)\n");
    write_file("/tmp/vcpm-v18-deaths/hdronly/include/hdr.h",
               "#pragma once\n");
    write_file(root + "/vcpm.json", R"JSON({
  "name": "deaths",
  "std": "c++20",
  "targets": { "app": { "type": "app", "src": ["src/main.cpp"] } },
  "deps": { "hdronly": { "path": "../hdronly" } }
})JSON");
    const auto c = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(c.code != 0 && contains(c.out, "no static archive"),
              "an archive-less install dies naming the gap — got: " +
                  trim(c.out));

    fs::remove_all("/tmp/vcpm-v18-deaths");
}

// ---------------------------------------------------------------------------
// 4. `vcpm init` — THE ZERO-FRICTION SCAFFOLD
// ---------------------------------------------------------------------------
//
// `vcpm init` scaffolds an idiomatic, immediately buildable project in the
// CURRENT directory: vcpm.json (app or --lib), src/main.cpp,
// tests/test_smoke.cpp, and .clangd (CompilationDatabase: .build — the LSP
// contract; compdb rides generate_project, so `vcpm build` births it). The
// scaffold must BUILD, RUN, and TEST out of the box — the proof is the
// lifecycle itself. A second init refuses (the manifest is the project's
// identity — never an overwrite); --app and --lib are mutually exclusive.

static void test_init() {
    // t1: the scaffold lands in an empty directory — all four files.
    const std::string root = "/tmp/vcpm-v18-init";
    fs::remove_all(root);
    fs::create_directories(root);
    unsetenv("VCPM_TARGET"); // hermetic
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' init");
    CHECK_MSG(b.code == 0,
              "vcpm init succeeds in an empty dir — got: " + trim(b.out));
    CHECK_MSG(fs::exists(root + "/vcpm.json") &&
                  fs::exists(root + "/src/main.cpp") &&
                  fs::exists(root + "/tests/test_smoke.cpp") &&
                  fs::exists(root + "/.clangd"),
              "the scaffold lands all four files (vcpm.json, src/main.cpp, "
              "tests/test_smoke.cpp, .clangd)");

    // t2: the .clangd rides the compdb contract (the LSP moment).
    std::ifstream clangd(root + "/.clangd");
    const std::string clangd_text((std::istreambuf_iterator<char>(clangd)),
                                  std::istreambuf_iterator<char>());
    CHECK_MSG(contains(clangd_text, "CompilationDatabase: .build"),
              "the .clangd points at .build (the compdb contract)");

    // t3: the scaffolded app BUILDS out of the box.
    const auto bb = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(bb.code == 0 && fs::exists(root + "/.build/bin/app"),
              "the scaffolded app builds — got: " + trim(bb.out));

    // t4: the scaffolded app RUNS (the start script is wired).
    const auto r = run("cd '" + root + "' && '" + g_vcpm + "' run");
    CHECK_MSG(r.code == 0 && contains(r.out, "hello from vcpm"),
              "the scaffolded app runs — got: " + trim(r.out));

    // t5: the scaffolded project TESTS (the test script is wired).
    const auto t = run("cd '" + root + "' && '" + g_vcpm + "' test");
    CHECK_MSG(t.code == 0 && contains(t.out, "smoke ok"),
              "the scaffolded project tests — got: " + trim(t.out));

    // t6: --lib scaffolds a LIB project — the lifecycle still holds.
    const std::string lroot = "/tmp/vcpm-v18-init-lib";
    fs::remove_all(lroot);
    fs::create_directories(lroot);
    const auto lb = run("cd '" + lroot + "' && '" + g_vcpm + "' init --lib");
    CHECK_MSG(lb.code == 0,
              "vcpm init --lib succeeds — got: " + trim(lb.out));
    std::ifstream lman(lroot + "/vcpm.json");
    const std::string ltext((std::istreambuf_iterator<char>(lman)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(ltext, "\"type\": \"lib\""),
              "the --lib scaffold declares a lib target");
    const auto lb2 = run("cd '" + lroot + "' && '" + g_vcpm + "' test");
    CHECK_MSG(lb2.code == 0 && contains(lb2.out, "smoke ok"),
              "the --lib scaffold tests (the lib links into the test) — got: " +
                  trim(lb2.out));

    // t7: a second init REFUSES (never an overwrite — the manifest is the
    // project's identity).
    const auto again = run("cd '" + root + "' && '" + g_vcpm + "' init");
    CHECK_MSG(again.code != 0 && contains(again.out, "refus"),
              "a second init refuses — got: " + trim(again.out));

    // t8: --app and --lib are mutually exclusive (one shape per project).
    const std::string xroot = "/tmp/vcpm-v18-init-x";
    fs::remove_all(xroot);
    fs::create_directories(xroot);
    const auto x = run("cd '" + xroot + "' && '" + g_vcpm + "' init --app --lib");
    CHECK_MSG(x.code != 0,
              "init --app --lib dies (mutually exclusive) — got: " +
                  trim(x.out));

    fs::remove_all(root);
    fs::remove_all(lroot);
    fs::remove_all(xroot);
}

// ---------------------------------------------------------------------------
// 4b. `vcpm init` — .gitignore hygiene
// ---------------------------------------------------------------------------
//
// The scaffolded project must not pollute git: .build/ and .dependencies/
// are generated. The scaffold gitignores them APPEND-ONCE — the same law
// the config block rides for .vcpmrc: a pre-existing .gitignore keeps
// every byte and gains the two lines; the lines never duplicate.

static void test_init_gitignore() {
    // t1: a fresh scaffold gitignores .build/ and .dependencies/.
    const std::string root = "/tmp/vcpm-v18-init-git";
    fs::remove_all(root);
    fs::create_directories(root);
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' init");
    CHECK_MSG(b.code == 0, "vcpm init succeeds — got: " + trim(b.out));
    std::ifstream gi(root + "/.gitignore");
    const std::string text((std::istreambuf_iterator<char>(gi)),
                           std::istreambuf_iterator<char>());
    CHECK_MSG(contains(text, ".build/") && contains(text, ".dependencies/"),
              "the scaffolded .gitignore covers .build/ and "
              ".dependencies/");

    // t2: a pre-existing .gitignore keeps its bytes and GAINS the lines.
    const std::string root2 = "/tmp/vcpm-v18-init-git2";
    fs::remove_all(root2);
    fs::create_directories(root2);
    write_file(root2 + "/.gitignore", "node_modules/\n");
    const auto b2 = run("cd '" + root2 + "' && '" + g_vcpm + "' init");
    CHECK_MSG(b2.code == 0,
              "vcpm init succeeds over a pre-existing .gitignore — got: " +
                  trim(b2.out));
    std::ifstream gi2(root2 + "/.gitignore");
    const std::string text2((std::istreambuf_iterator<char>(gi2)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(text2, "node_modules/") && contains(text2, ".build/"),
              "the pre-existing .gitignore keeps its content and gains "
              ".build/ — got: " + text2);

    fs::remove_all(root);
    fs::remove_all(root2);
}

// `vcpm package` : the release archive. `vcpm package
// [--format tar.zst|zip] [--prefix <dir>]` reads the install receipt
// (<prefix>/share/<name>/.vcpm-receipt.json — the staging truth),
// VERIFIES every listed file (existence + SHA-256 — the receipt is the
// manifest of record, a mismatch dies naming the file), and bundles the
// verified tree (receipt included — self-describing) into
// <name>[-<version>].tar.zst / .zip in the CWD. The tar.zst channel is
// REPRODUCIBLE by law (sorted members, fixed mtime, fixed ownership —
// byte-identical across runs, pinned). .deb awaits a deb box (the probe
// law — dpkg-deb decides).

static void test_package() {
    const std::string root = "/tmp/vcpm-v18-package";
    const std::string prefix = root + "/prefix";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_PREFIX"); // hermetic — the flag is the intent

    // The fixture: an app + an install block. install --prefix stages the
    // tree (build + copy + receipt); package bundles it.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "packer",
  "version": "1.0.0",
  "std": "c++20",
  "targets": { "packapp": { "type": "app", "src": ["src/main.cpp"] } },
  "install": { "targets": ["packapp"] }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
int main() { std::printf("packer says hi\n"); return 0; }
)CPP");

    // t1: the stage — install --prefix builds + stages + writes the receipt.
    const auto i = run("cd '" + root + "' && '" + g_vcpm +
                       "' install --prefix '" + prefix + "'");
    CHECK_MSG(i.code == 0 &&
                  fs::exists(prefix + "/share/packer/.vcpm-receipt.json"),
              "the stage lands the receipt — got: " + trim(i.out));

    // t2: the tar.zst package — the default format, the versioned name.
    const auto p = run("cd '" + root + "' && '" + g_vcpm +
                       "' package --prefix '" + prefix + "'");
    CHECK_MSG(p.code == 0 && fs::exists(root + "/packer-1.0.0.tar.zst"),
              "vcpm package produces packer-1.0.0.tar.zst — got: " +
                  trim(p.out));

    // t3: the archive carries the staged files + the receipt (the tree, not
    // the source tree — the install truth).
    const auto l = run("zstd -d '" + root + "/packer-1.0.0.tar.zst' -c | tar -t");
    CHECK_MSG(l.code == 0 && contains(l.out, "bin/packapp") &&
                  contains(l.out, "share/packer/.vcpm-receipt.json"),
              "the archive carries the staged tree + receipt — got: " +
                  trim(l.out));

    // t4: THE REPRODUCIBILITY LAW — a second run is byte-identical (sorted
    // members, fixed mtime, fixed ownership: the spec's own word). The hash
    // comparison pins the FIRST 64 hex chars — sha256sum's output carries
    // the filename, which differs by design. The copy is ec-guarded: a test
    // must never crash (the RED state has no archive to copy — the throw
    // would kill the harness before any verdict).
    std::error_code cec;
    fs::copy_file(root + "/packer-1.0.0.tar.zst", root + "/first.tar.zst",
                  cec);
    const auto p2 = run("cd '" + root + "' && '" + g_vcpm +
                        "' package --prefix '" + prefix + "'");
    const auto h1 = run("sha256sum '" + root + "/first.tar.zst'");
    const auto h2 = run("sha256sum '" + root + "/packer-1.0.0.tar.zst'");
    CHECK_MSG(!cec && p2.code == 0 && h1.out.size() >= 64 &&
                  h2.out.size() >= 64 &&
                  h1.out.substr(0, 64) == h2.out.substr(0, 64),
              "the second package is byte-identical — got: " + trim(h1.out) +
                  " vs " + trim(h2.out));

    // t5: the zip format — the same tree, the same name, the other shape.
    const auto z = run("cd '" + root + "' && '" + g_vcpm +
                       "' package --format zip --prefix '" + prefix + "'");
    CHECK_MSG(z.code == 0 && fs::exists(root + "/packer-1.0.0.zip"),
              "vcpm package --format zip produces the .zip — got: " +
                  trim(z.out));

    // t6: an unknown format dies naming the closed set (no mystery flag).
    const auto bad = run("cd '" + root + "' && '" + g_vcpm +
                         "' package --format tar.gz");
    CHECK_MSG(bad.code != 0 && contains(bad.out, "tar.zst") &&
                  contains(bad.out, "zip"),
              "an unknown format dies naming the closed set — got: " +
                  trim(bad.out));

    // t7: THE INTEGRITY LAW — a tampered staged file dies naming it (the
    // receipt's hashes are the manifest of record).
    write_file(prefix + "/bin/packapp", "garbage\n");
    const auto t = run("cd '" + root + "' && '" + g_vcpm +
                       "' package --prefix '" + prefix + "'");
    CHECK_MSG(t.code != 0 && contains(t.out, "bin/packapp"),
              "a tampered file dies naming it — got: " + trim(t.out));

    // t8: no receipt (never installed) dies honestly, naming the path.
    const auto nr = run("cd '" + root + "' && '" + g_vcpm +
                        "' package --prefix '" + root + "/nowhere'");
    CHECK_MSG(nr.code != 0 && contains(nr.out, "no install receipt"),
              "a missing receipt dies honestly — got: " + trim(nr.out));

    // t9: no prefix dies honestly (the install law's own posture).
    const auto np = run("cd '" + root + "' && '" + g_vcpm + "' package");
    CHECK_MSG(np.code != 0 && contains(np.out, "prefix"),
              "no prefix dies honestly — got: " + trim(np.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_cmake_bridge_happy();
    test_cmake_bridge_pc_channel();
    test_cmake_bridge_honest_deaths();
    test_init();
    test_init_gitignore();
    test_package();
    return harness::summary("test_adoption");
}