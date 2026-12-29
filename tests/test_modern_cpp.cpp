// tests/test_modern_cpp.cpp — modern C++ velocity.
//
// THE SANITIZER LAW (--sanitize=asan,ubsan): the flag rides compile
// AND link edges (the runtime ships with the link); clean tests stay clean
// (no false positives — pinned); an intentional heap-overflow test DIES
// under the sanitizer (ASan's report reaches the log, the nonzero exit
// propagates) and PASSES without it (the switch is the flag's, pinned BOTH
// ways — the law, one octave up). The closed set is the spec's own
// words: asan|ubsan|tsan; an unknown member dies naming it.
//
// THE PROFILE LAW (top-level "profile"): debug|release|
// relwithdebinfo|size — semantics in, flags out (the emitter translates),
// mutually exclusive with "optimize" at parse (one meaning, one source).
// The tree RELOCATES per profile (.build/<profile> native, .build/<triple>/
// <profile> under the axis); ABSENT profile leaves today's .build untouched.
//
// THE MODULES CHANNEL ("modules" target member): the target's module
// interfaces compile to objects + BMI side effects; the importer edges ride
// an order-only dep on the interface object (ordering AND freshness, no $in
// pollution). The emitter TRANSLATES per the probed family: GCC's gcm.cache
// is implicit; clang needs an explicit -fmodule-file=<mod>=<path>.
//
// LTO/COVERAGE/LINT (per-invocation flags): --lto and --coverage
// ride the compile AND link edges like --sanitize (-flto / --coverage);
// --lint runs clang-tidy (probe-gated) with a bug-catching default check
// set — warnings reported, not fatal.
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
// 1. THE SANITIZER LAW
// ---------------------------------------------------------------------------

static void test_sanitize() {
    const std::string root = "/tmp/vcpm-v17-r1-proj";
    fs::remove_all(root);

    // The fixture: a CLEAN test (passes with and without sanitizers — the
    // no-false-positives pin) and a DIRTY test (intentional heap-buffer-
    // overflow READ: one int past a heap int[1] — without ASan the heap is
    // mapped, the read succeeds, the test passes; with ASan the redzone
    // screams). The test script rides the spec's own workflow: bare
    // `vcpm test --sanitize=...`.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity1",
  "std": "c++20",
  "targets": {
    "clean_test": { "type": "test", "src": ["tests/clean_test.cpp"] },
    "dirty_test": { "type": "test", "src": ["tests/dirty_test.cpp"] }
  },
  "scripts": {
    "test": "rc=0; for t in .build/bin/*_test; do \"$t\" || rc=1; done; exit $rc"
  }
})JSON");
    write_file(root + "/tests/clean_test.cpp", R"CPP(#include <cstdio>
int main() {
    int* p = new int[1];
    p[0] = 42;
    bool ok = (p[0] == 42);
    delete[] p;
    std::printf("clean says %s\n", ok ? "ok" : "bad");
    return ok ? 0 : 1;
}
)CPP");
    write_file(root + "/tests/dirty_test.cpp", R"CPP(#include <cstdio>
int main() {
    int* p = new int[1];
    p[0] = 42;
    // THE INTENTIONAL UB: one element past the allocation. Without ASan the
    // heap is mapped — the read succeeds, the test passes. With ASan the
    // redzone screams. The flag is the switch, pinned both ways.
    volatile int leaked = p[1];
    (void)leaked;
    delete[] p;
    std::printf("dirty says pass\n");
    return 0;
}
)CPP");

    // t1 THE BASELINE: no flag → both tests pass (the dirty one passes
    // because the UB is silent — that is the POINT of the two-sided pin).
    const auto b0 = run("cd '" + root + "' && '" + g_vcpm + "' test");
    CHECK_MSG(b0.code == 0, "the flag-less test run passes — got: " +
                                trim(b0.out));

    // t2 THE FLAG: --sanitize=asan → the dirty test DIES: ASan's report
    // reaches the log, the nonzero exit propagates through the script.
    const auto b1 = run("cd '" + root + "' && '" + g_vcpm +
                        "' test --sanitize=asan");
    CHECK_MSG(b1.code != 0, "--sanitize=asan makes the dirty test die — got: " +
                                trim(b1.out));
    CHECK_MSG(contains(b1.out, "AddressSanitizer"),
              "ASan's report reaches the log — got: " + trim(b1.out));

    // t3 NO FALSE POSITIVES: the clean test alone passes under the
    // sanitizer (pattern selection — manifest-driven, never filename).
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm +
                        "' test clean_test --sanitize=asan");
    CHECK_MSG(b2.code == 0, "the clean test stays clean under asan — got: " +
                                trim(b2.out));

    // t4 THE CLOSED SET: an unknown member dies naming it.
    const auto b3 = run("cd '" + root + "' && '" + g_vcpm +
                        "' build --sanitize=nonsense");
    CHECK_MSG(b3.code != 0, "an unknown sanitizer dies — got: " + trim(b3.out));
    CHECK_MSG(contains(b3.out, "nonsense"),
              "the death names the member — got: " + trim(b3.out));

    // t5 THE GRAPH ORACLE: the comma list rides the compile AND link rules —
    // TRANSLATED (semantics in, flags out): the graph carries the PROBED
    // toolchain's own words. g++ first (the probe law): GCC knows
    // address/undefined/thread; clang knows asan/ubsan/tsan. The oracle
    // MIRRORS the probe — provenance over folklore.
    const auto b4 = run("cd '" + root + "' && '" + g_vcpm +
                        "' build --sanitize=asan,ubsan");
    CHECK_MSG(b4.code == 0, "the comma-list build succeeds — got: " +
                                trim(b4.out));
    const auto has_gpp = run("command -v g++");
    const std::string expect =
        has_gpp.code == 0 ? "-fsanitize=address,undefined"
                          : "-fsanitize=asan,ubsan";
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, expect),
              "the translated list rides the graph — got: " + graph);

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 2. THE PCH CHANNEL ("pch" target member)
// ---------------------------------------------------------------------------
//
// THE MECHANISM, probed to the bone: GCC's -include resolves the header
// FIRST, and the .gch is honored only beside the RESOLVED header — an -I-
// staged .gch loses to a resolvable original. So the emitter stages a COPY
// of the header under the build tree, compiles the .gch from the staged
// copy (path-consistent with -include), and points -include at the staged
// path. The binary's output proves the staged .gch path won (probe: a
// staged header saying 2 beat the root's 42).

static void test_pch() {
    const std::string root = "/tmp/vcpm-v17-r2-proj";
    fs::remove_all(root);

    // The fixture: pch_app declares "pch": "src/pch.hpp"; its TU uses the
    // pch symbol WITHOUT including it (the injection claim — the symbol
    // resolves ONLY via -include). plain_app declares NO pch (the
    // per-target switch, pinned).
    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity2",
  "std": "c++20",
  "targets": {
    "pch_app": {
      "type": "app",
      "src": ["src/pch_user.cpp"],
      "pch": "src/pch.hpp"
    },
    "plain_app": { "type": "app", "src": ["src/plain_user.cpp"] }
  }
})JSON");
    write_file(root + "/src/pch.hpp",
               "#pragma once\n#include <cstdio>\n"
               "inline int pch_answer() { return std::printf(\"pch says %d"
               "\\n\", 42); }\n");
    write_file(root + "/src/pch_user.cpp",
               "int pch_answer();\n"
               "// pch_answer returns printf's char count — main owns the\n"
               "// exit code, not the fixture's accident.\n"
               "int main() { pch_answer(); return 0; }\n");
    write_file(root + "/src/plain_user.cpp",
               "#include <cstdio>\n"
               "int main() { std::printf(\"plain\\n\"); return 0; }\n");

    // t1 THE ARTIFACT: the build stages the header copy + the .gch under
    // the build tree — never the source tree (the sacred law).
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the pch build succeeds — got: " + trim(b.out));
    CHECK_MSG(fs::exists(root + "/.build/pch/pch_app/src/pch.hpp"),
              "the staged header copy exists — got: " + trim(b.out));
    CHECK_MSG(fs::exists(root + "/.build/pch/pch_app/src/pch.hpp.gch"),
              "the .gch exists — got: " + trim(b.out));

    // t2 THE INJECTION: the pch TU runs — the symbol resolved via the
    // staged -include path (staged bytes, not claims).
    const auto r = run("'" + root + "/.build/bin/pch_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "pch says 42"),
              "the pch app runs — got: " + trim(r.out));

    // t3 THE GRAPH: the cxx_pch edge carries -include at the staged path,
    // declares the ORIGINAL header (the freshness oracle — before any ||),
    // rides the .gch order-only, and compiles $srcs (the declared header
    // never reaches the command line).
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "-include .build/pch/pch_app/src/pch.hpp"),
              "the cxx_pch edge carries -include at the staged path — got: " +
                  graph);
    bool orig_declared = false;
    bool gch_order_only = false;
    bool srcs_set = false;
    {
        std::istringstream ls(graph);
        std::string line;
        while (std::getline(ls, line)) {
            if (line.rfind(
                    "build .build/obj/pch_app/src/pch_user.o: cxx_pch",
                    0) == 0) {
                const size_t oo = line.find("||");
                const size_t orig = line.find(" src/pch.hpp ");
                orig_declared = orig != std::string::npos &&
                                (oo == std::string::npos || orig < oo);
                gch_order_only =
                    oo != std::string::npos &&
                    line.find(".build/pch/pch_app/src/pch.hpp.gch") !=
                        std::string::npos;
            }
            if (line == "  srcs =src/pch_user.cpp") srcs_set = true;
        }
    }
    CHECK_MSG(orig_declared,
              "the edge declares the original header (freshness oracle) — "
              "got: " +
                  graph);
    CHECK_MSG(gch_order_only, "the .gch rides order-only — got: " + graph);
    CHECK_MSG(srcs_set, "the edge compiles $srcs — got: " + graph);

    // t4 THE PER-TARGET SWITCH: plain_app stages NOTHING (no pch directory,
    // no -include on its edge).
    CHECK_MSG(!fs::exists(root + "/.build/pch/plain_app"),
              "the no-pch target stages nothing — got: " + trim(b.out));
    CHECK_MSG(!contains(graph, "-include .build/pch/plain_app"),
              "the no-pch target's edge carries no -include — got: " + graph);

    // t5 THE SCHEMA PIN: a non-string "pch" dies at parse naming the member.
    write_file(root + "/bad.json", R"JSON({
  "name": "velocity3",
  "std": "c++20",
  "targets": {
    "bad_app": { "type": "app", "src": ["src/plain_user.cpp"], "pch": 42 }
  }
})JSON");
    const auto bad = run("cd '" + root + "' && '" + g_vcpm +
                         "' build bad.json");
    CHECK_MSG(bad.code != 0, "a non-string pch dies — got: " + trim(bad.out));
    CHECK_MSG(contains(bad.out, "pch"),
              "the death names the member — got: " + trim(bad.out));

    // t6 THE FRESHNESS LAW: edit the pch header (42 -> 43); the rebuild
    // recompiles the pch TU — the inline body rides the -include into the
    // user object, so a stale object keeps printing the old number. The
    // whole chain in one pin: edit -> rebuild -> the binary says 43.
    write_file(root + "/src/pch.hpp",
               "#pragma once\n#include <cstdio>\n"
               "inline int pch_answer() { return std::printf(\"pch says %d"
               "\\n\", 43); }\n");
    const auto b3 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b3.code == 0,
              "the edited-pch rebuild succeeds — got: " + trim(b3.out));
    const auto r3 = run("'" + root + "/.build/bin/pch_app'");
    CHECK_MSG(r3.code == 0 && contains(r3.out, "pch says 43"),
              "the rebuilt binary carries the new pch body — got: " +
                  trim(r3.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 3. UNITY BATCHING ("unity" target member)
// ---------------------------------------------------------------------------
//
// "unity": <batch_size> groups the target's sources into batches; each
// batch becomes ONE generated .cpp of #include lines (paths relative to the
// generated file's directory — quoted includes resolve from the including
// file's dir), compiled as ONE translation unit. The freshness law holds:
// the unity rule's edge + the depfile both track the sources.

static void test_unity() {
    const std::string root = "/tmp/vcpm-v17-r3-proj";
    fs::remove_all(root);

    // The fixture: 4 sources (glob-sorted a,b,c,d), batch size 2 → batch1 =
    // {a,b}, batch2 = {c,d}. main lives in a.cpp and calls the rest — the
    // link proves the batches compiled as TUs.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity4",
  "std": "c++20",
  "targets": {
    "unity_app": {
      "type": "app",
      "src": ["src/*.cpp"],
      "unity": 2
    }
  }
})JSON");
    write_file(root + "/src/a.cpp", R"CPP(#include <cstdio>
int ub(void);
int uc(void);
int ud(void);
int main() {
    std::printf("unity says %d\n", 1 + ub() + uc() + ud());
    return 0;
}
)CPP");
    write_file(root + "/src/b.cpp", "int ub(void) { return 2; }\n");
    write_file(root + "/src/c.cpp", "int uc(void) { return 3; }\n");
    write_file(root + "/src/d.cpp", "int ud(void) { return 4; }\n");

    // t1 THE BATCHES: the build succeeds; one generated .cpp per batch.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the unity build succeeds — got: " + trim(b.out));
    CHECK_MSG(fs::exists(root + "/.build/unity/unity_app/batch1.cpp") &&
                  fs::exists(root + "/.build/unity/unity_app/batch2.cpp"),
              "one .cpp per batch — got: " + trim(b.out));

    // t2 THE SPLIT: batch1 carries a+b, never c+d (the glob-sorted order,
    // consecutive chunks — determinism is a law).
    std::ifstream b1_in(root + "/.build/unity/unity_app/batch1.cpp");
    const std::string b1((std::istreambuf_iterator<char>(b1_in)),
                         std::istreambuf_iterator<char>());
    CHECK_MSG(contains(b1, "src/a.cpp") && contains(b1, "src/b.cpp"),
              "batch1 carries the first chunk — got: " + b1);
    CHECK_MSG(!contains(b1, "src/c.cpp") && !contains(b1, "src/d.cpp"),
              "batch1 never carries the second chunk — got: " + b1);

    // t3 THE PRODUCT: the binary runs — the batches linked as TUs.
    const auto r = run("'" + root + "/.build/bin/unity_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "unity says 10"),
              "the unity app runs — got: " + trim(r.out));

    // t4 THE OBJECTS: TWO unity objects, not four (the batching is real).
    CHECK_MSG(fs::exists(root + "/.build/obj/unity_app/unity/batch1.o") &&
                  fs::exists(root + "/.build/obj/unity_app/unity/batch2.o"),
              "two unity objects — got: " + trim(b.out));

    // t5 THE FRESHNESS LAW: an immediate rebuild is no work; an edited
    // source forces the unity rule + the recompile (the depfile law holds
    // through the generated layer).
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b2.code == 0 && contains(b2.out, "no work to do"),
              "the immediate rebuild is no work — got: " + trim(b2.out));
    write_file(root + "/src/b.cpp", "int ub(void) { return 5; }\n");
    const auto b3 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b3.code == 0 &&
                  (contains(b3.out, "UNITY") || contains(b3.out, "CXX")),
              "the edited source forces a rebuild — got: " + trim(b3.out));

    // t6 THE SCHEMA PIN: non-integer and zero both die naming the member.
    write_file(root + "/bad1.json", R"JSON({
  "name": "velocity5",
  "std": "c++20",
  "targets": { "u": { "type": "app", "src": ["src/a.cpp"], "unity": "two" } }
})JSON");
    const auto bad1 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad1.json");
    CHECK_MSG(bad1.code != 0 && contains(bad1.out, "unity"),
              "a non-integer unity dies naming the member — got: " +
                  trim(bad1.out));
    write_file(root + "/bad2.json", R"JSON({
  "name": "velocity6",
  "std": "c++20",
  "targets": { "u": { "type": "app", "src": ["src/a.cpp"], "unity": 0 } }
})JSON");
    const auto bad2 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad2.json");
    CHECK_MSG(bad2.code != 0 && contains(bad2.out, "unity"),
              "zero unity dies naming the member — got: " + trim(bad2.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 4. PROFILE CACHES (top-level "profile" member)
// ---------------------------------------------------------------------------
//
// "profile": debug|release|relwithdebinfo|size — the law:
// semantics in, flags out (debug→-O0 -g, release→-O3 -DNDEBUG,
// relwithdebinfo→-O2 -g, size→-Os), mutually exclusive with "optimize" at
// parse (one meaning, one source). The tree RELOCATES: .build/<profile>
// native, .build/<triple>/<profile> under the axis. ABSENT profile = today's
// .build unchanged — every existing path oracle stays untouched.

static void test_profiles() {
    const std::string root = "/tmp/vcpm-v17-r4-proj";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET"); // hermetic: the shell's env never leaks in

    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity7",
  "std": "c++20",
  "profile": "debug",
  "targets": {
    "prof_app": { "type": "app", "src": ["src/main.cpp"] }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
int main() { std::printf("profile says hi\n"); return 0; }
)CPP");

    // t1 THE RELOCATION: the tree lives under .build/debug/ and the old
    // location stays EMPTY (the relocation is real, not additive).
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the debug build succeeds — got: " + trim(b.out));
    CHECK_MSG(fs::exists(root + "/.build/debug/build.ninja") &&
                  fs::exists(root + "/.build/debug/bin/prof_app"),
              "the graph and binary land under .build/debug/ — got: " +
                  trim(b.out));
    CHECK_MSG(!fs::exists(root + "/.build/build.ninja"),
              "the unprofiled .build/ location stays empty — got: " +
                  trim(b.out));

    // t2 THE FLAGS: the graph carries the debug translation verbatim.
    std::ifstream g1_in(root + "/.build/debug/build.ninja");
    const std::string graph1((std::istreambuf_iterator<char>(g1_in)),
                             std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph1, "-O0 -g"),
              "the debug profile translates to -O0 -g — got: " + trim(b.out));

    // t3 THE PRODUCT: the binary runs.
    const auto r = run("'" + root + "/.build/debug/bin/prof_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "profile says hi"),
              "the profiled app runs — got: " + trim(r.out));

    // t4 THE ISOLATION: switch the manifest to release; BOTH trees survive
    // with their own binaries (the caches never clobber), and the release
    // graph carries its own translation.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity7",
  "std": "c++20",
  "profile": "release",
  "targets": {
    "prof_app": { "type": "app", "src": ["src/main.cpp"] }
  }
})JSON");
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b2.code == 0, "the release build succeeds — got: " + trim(b2.out));
    CHECK_MSG(fs::exists(root + "/.build/release/bin/prof_app") &&
                  fs::exists(root + "/.build/debug/bin/prof_app"),
              "both trees survive with their own binaries — got: " +
                  trim(b2.out));
    std::ifstream g2_in(root + "/.build/release/build.ninja");
    const std::string graph2((std::istreambuf_iterator<char>(g2_in)),
                             std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph2, "-O3 -DNDEBUG"),
              "the release profile translates to -O3 -DNDEBUG — got: " +
                  trim(b2.out));

    // t5 THE INCREMENTAL LAW: an immediate rebuild of release is no work.
    const auto b3 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b3.code == 0 && contains(b3.out, "no work to do"),
              "the immediate release rebuild is no work — got: " + trim(b3.out));

    // t6 THE AXIS COMPOSITION: under the target axis the tree is
    // .build/<triple>/<profile> — the toolchain rides the host compilers.
    const std::string tc = root + "/toolchain.json";
    write_file(tc, R"JSON({
  "triple": "fake-profile-triple",
  "os": "linux",
  "arch": "x86_64",
  "cxx": "g++",
  "ar": "ar",
  "cflags": [],
  "ldflags": [],
  "emulator": "",
  "run_artifact_ext": ""
})JSON");
    const auto b4 = run("cd '" + root + "' && '" + g_vcpm + "' build --target '" +
                        tc + "'");
    CHECK_MSG(b4.code == 0 &&
                  fs::exists(root +
                             "/.build/fake-profile-triple/release/build.ninja"),
              "the axis composes: .build/<triple>/<profile> — got: " +
                  trim(b4.out));

    // t7 THE EXCLUSIVITY: profile + optimize both die naming both members
    // (one meaning, one source).
    write_file(root + "/bad1.json", R"JSON({
  "name": "velocity8",
  "std": "c++20",
  "profile": "debug",
  "optimize": 2,
  "targets": { "u": { "type": "app", "src": ["src/main.cpp"] } }
})JSON");
    const auto bad1 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad1.json");
    CHECK_MSG(bad1.code != 0 && contains(bad1.out, "profile") &&
                  contains(bad1.out, "optimize"),
              "profile + optimize dies naming both — got: " + trim(bad1.out));

    // t8 THE DOMAIN: an unknown profile dies echoing the value and listing
    // the domain.
    write_file(root + "/bad2.json", R"JSON({
  "name": "velocity9",
  "std": "c++20",
  "profile": "turbo",
  "targets": { "u": { "type": "app", "src": ["src/main.cpp"] } }
})JSON");
    const auto bad2 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad2.json");
    CHECK_MSG(bad2.code != 0 && contains(bad2.out, "turbo") &&
                  contains(bad2.out, "debug") && contains(bad2.out, "release") &&
                  contains(bad2.out, "relwithdebinfo") &&
                  contains(bad2.out, "size"),
              "an unknown profile dies listing the domain — got: " +
                  trim(bad2.out));

    // t9 THE TYPE PIN: a non-string profile dies naming the member.
    write_file(root + "/bad3.json", R"JSON({
  "name": "velocity10",
  "std": "c++20",
  "profile": 3,
  "targets": { "u": { "type": "app", "src": ["src/main.cpp"] } }
})JSON");
    const auto bad3 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad3.json");
    CHECK_MSG(bad3.code != 0 && contains(bad3.out, "profile"),
              "a non-string profile dies naming the member — got: " +
                  trim(bad3.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 5. THE MODULES CHANNEL ("modules" target member)
// ---------------------------------------------------------------------------
//
// "modules": ["src/foo.cppm"] — the target's module INTERFACES. Five probes
// pinned the mechanism BEFORE schema: GCC's -fmodules writes gcm.cache/<mod>.gcm
// (cwd-relative, named by MODULE NAME, implicit lookup by the importer);
// clang's -fmodules writes the .pcm beside the OUTPUT .o (named by source
// stem) and the importer DIES without an explicit -fmodule-file=<mod>=<path>.
// The emitter TRANSLATES per the probed family (semantics in, flags out):
// the interface edge compiles to an object + BMI side effect; the importer
// edges ride an ORDER-ONLY dep on the interface object (the BMI rides as a
// side effect — ordering AND freshness in one dep, no $in pollution: the
// pch lesson). Single-level first cut: an interface importing another
// interface is not yet supported.

// THE CAPABILITY PROBE (the cmake bridge's own law): the module laws ride
// a toolchain that can parse `export module` AND accept the flag vcpm
// itself emits — -fmodules rides EVERY compile edge of a modules target
// (the cppflags law, ninja.hpp). Apple clang knows -fmodules but rejects
// `export module`; GCC 13 accepts `export module` bare but NOT -fmodules;
// only a toolchain that rides BOTH (GCC ≥14-era, clang ≥16-era) can run
// the channel — and vcpm's toolchain order (g++ first) decides WHO rides.
// The probe mirrors that invocation exactly; a toolchain that fails it
// skips the suite's module laws — the same probe-and-skip law the cmake
// bridge rides.
static bool modules_supported() {
    const std::string root = "/tmp/vcpm-v17-modprobe";
    fs::remove_all(root);
    write_file(root + "/probe.cppm",
               "export module probe;\nexport int probe_val() { return 1; }\n");
    for (const char* cxx : {"g++", "clang++"}) {
        if (run("command -v " + std::string(cxx)).code != 0) continue;
        const auto r = run(std::string(cxx) + " -fmodules -std=c++20 -c '" +
                           root + "/probe.cppm' -o '" + root + "/probe.o'");
        fs::remove_all(root);
        return r.code == 0; // vcpm's choice IS the first compiler present
    }
    fs::remove_all(root);
    return false;
}

static void test_modules() {
    if (!modules_supported()) {
        std::printf("SKIP test_modules: the toolchain cannot compile "
                    "`export module`\n");
        return;
    }
    const std::string root = "/tmp/vcpm-v17-r5-proj";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET"); // hermetic

    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity11",
  "std": "c++20",
  "targets": {
    "mod_app": {
      "type": "app",
      "src": ["src/main.cpp"],
      "modules": ["src/foo.cppm"]
    }
  }
})JSON");
    write_file(root + "/src/foo.cppm", R"CPP(export module foo;
export int bar() { return 42; }
)CPP");
    write_file(root + "/src/main.cpp", R"CPP(import foo;
#include <cstdio>
int main() { std::printf("module says %d\n", bar()); return 0; }
)CPP");

    // t1 THE BUILD: the interface + importer compile, the binary links.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the modules build succeeds — got: " + trim(b.out));

    // t2 THE PRODUCT: the binary runs — the module symbol resolves.
    const auto r = run("'" + root + "/.build/bin/mod_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "module says 42"),
              "the modules app runs — got: " + trim(r.out));

    // t3 THE BMI: the compiled module interface lands where the PROBED
    // family puts it (the graph oracle mirrors the probe — provenance over
    // folklore). g++: gcm.cache/foo.gcm (cwd-relative, module-named).
    // clang: .build/obj/mod_app/src/foo.pcm (beside the output .o).
    const auto has_gpp = run("command -v g++");
    const bool gcc_family = has_gpp.code == 0;
    const std::string bmi = gcc_family
                                ? root + "/gcm.cache/foo.gcm"
                                : root + "/.build/obj/mod_app/src/foo.pcm";
    CHECK_MSG(fs::exists(bmi), "the BMI lands beside the family's law (" +
                                   bmi + ") — got: " + trim(b.out));

    // t4 THE GRAPH ORACLE: the family-translated flags ride the compile
    // edges. BOTH families ride -fmodules; ONLY clang rides the explicit
    // -fmodule-file mapping (GCC's gcm.cache lookup is implicit).
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "-fmodules"),
              "the -fmodules flag rides the graph — got: " + trim(b.out));
    if (gcc_family) {
        CHECK_MSG(!contains(graph, "-fmodule-file"),
                  "gcc rides no -fmodule-file (implicit gcm.cache) — got: " +
                      trim(b.out));
    } else {
        CHECK_MSG(contains(graph, "-fmodule-file=foo="),
                  "clang rides the explicit BMI mapping — got: " + trim(b.out));
    }

    // t4b THE FRESHNESS MECHANISM: the importer edge lists the interface
    // object as a DECLARED dep (before any ||), not order-only. Order-only
    // orders but never triggers an mtime rebuild — an importer riding it
    // would keep the old BMI forever (the staleness class this pin kills).
    bool iface_declared = false;
    {
        std::istringstream ls(graph);
        std::string line;
        while (std::getline(ls, line)) {
            if (line.rfind("build .build/obj/mod_app/src/main.o: cxx_mod",
                           0) != 0)
                continue;
            const size_t pos = line.find(".build/obj/mod_app/src/foo.o");
            const size_t oo = line.find("||");
            iface_declared = pos != std::string::npos &&
                             (oo == std::string::npos || pos < oo);
        }
    }
    CHECK_MSG(iface_declared,
              "the importer edge declares the interface object — got: " +
                  graph);

    // t5 THE FRESHNESS LAW: edit the interface (42 → 43); the rebuild
    // regenerates the BMI, recompiles the importer (the DECLARED dep on
    // the interface object — t4b), relinks — the binary now says 43. The
    // whole chain in one pin.
    write_file(root + "/src/foo.cppm", R"CPP(export module foo;
export int bar() { return 43; }
)CPP");
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b2.code == 0, "the edited-interface rebuild succeeds — got: " +
                                trim(b2.out));
    const auto r2 = run("'" + root + "/.build/bin/mod_app'");
    CHECK_MSG(r2.code == 0 && contains(r2.out, "module says 43"),
              "the rebuilt binary carries the new module body — got: " +
                  trim(r2.out));

    // t6 THE SCHEMA PIN: a non-array "modules" dies naming the member.
    write_file(root + "/bad1.json", R"JSON({
  "name": "velocity12",
  "std": "c++20",
  "targets": { "u": { "type": "app", "src": ["src/main.cpp"],
                      "modules": "src/foo.cppm" } }
})JSON");
    const auto bad1 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad1.json");
    CHECK_MSG(bad1.code != 0 && contains(bad1.out, "modules"),
              "a non-array modules dies naming the member — got: " +
                  trim(bad1.out));

    // t7 THE STRUCTURAL EXCLUSION: a custom target declaring "modules"
    // dies (the compile channels are built-in-only meaning).
    write_file(root + "/bad2.json", R"JSON({
  "name": "velocity13",
  "std": "c++20",
  "targets": { "u": { "type": "custom", "cmd": "touch {{out}}",
                      "inputs": ["src/main.cpp"], "outputs": ["x.txt"],
                      "modules": ["src/foo.cppm"] } }
})JSON");
    const auto bad2 = run("cd '" + root + "' && '" + g_vcpm +
                          "' build bad2.json");
    CHECK_MSG(bad2.code != 0 && contains(bad2.out, "modules"),
              "a custom target's modules dies naming the member — got: " +
                  trim(bad2.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 6. LTO / COVERAGE / LINT (per-invocation flags)
// ---------------------------------------------------------------------------
//
// The law: per-invocation flags (--lto, --coverage, --lint)
// ride like --sanitize (the precedent) — zero manifest footprint,
// per-run semantics. --lto and --coverage ride the compile AND link edges
// (the -flto / --coverage PAIR: the IR compiles in, the link resolves it /
// the .gcno instruments, the gcov runtime records). --lint runs clang-tidy
// (probe-gated: the probe law — have_command decides) with a bug-catching
// default check set; warnings are REPORTED, not fatal (clang-tidy's own
// exit law). The .gcno/.gcda land beside the object (probed).

static void test_lto_coverage_lint() {
    const std::string root = "/tmp/vcpm-v17-r6-proj";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET"); // hermetic

    write_file(root + "/vcpm.json", R"JSON({
  "name": "velocity14",
  "std": "c++20",
  "targets": {
    "flag_app": { "type": "app", "src": ["src/main.cpp"] }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
int main() { std::printf("flags say hi\n"); return 0; }
)CPP");

    // t1 --lto: the build succeeds; the graph carries -flto; the binary runs
    // (LTO didn't break it).
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build --lto");
    CHECK_MSG(b.code == 0, "the --lto build succeeds — got: " + trim(b.out));
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "-flto"),
              "the graph carries -flto — got: " + trim(b.out));
    const auto r = run("'" + root + "/.build/bin/flag_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "flags say hi"),
              "the LTO binary runs — got: " + trim(r.out));

    // t2 --coverage: the graph carries --coverage; the .gcno lands beside
    // the object at compile time; RUNNING the binary produces the .gcda
    // (the runtime record — the whole point of coverage).
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm +
                        "' build --coverage");
    CHECK_MSG(b2.code == 0,
              "the --coverage build succeeds — got: " + trim(b2.out));
    std::ifstream nin2(root + "/.build/build.ninja");
    const std::string graph2((std::istreambuf_iterator<char>(nin2)),
                             std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph2, "--coverage"),
              "the graph carries --coverage — got: " + trim(b2.out));
    CHECK_MSG(fs::exists(root + "/.build/obj/flag_app/src/main.gcno"),
              "the .gcno lands beside the object — got: " + trim(b2.out));
    run("'" + root + "/.build/bin/flag_app'");
    CHECK_MSG(fs::exists(root + "/.build/obj/flag_app/src/main.gcda"),
              "running the binary produces the .gcda — got: " + trim(b2.out));

    // t3 --lint: a null-deref source gets flagged by clang-tidy; the build
    // SUCCEEDS (lint warnings are reported, not fatal — clang-tidy's own
    // exit law). THE PROBE IS THE LAW, NOW HONEST: clang-tidy may not ride
    // this box (product refuses --lint without it — a box without it cannot
    // pin this path; the cmake bridge's own probe-and-skip law).
    if (run("command -v clang-tidy").code != 0) {
        std::printf("SKIP test_lint: clang-tidy not on PATH\n");
    } else {
        write_file(root + "/lint/vcpm.json", R"JSON({
  "name": "velocity15",
  "std": "c++20",
  "targets": { "lint_app": { "type": "app", "src": ["src/nullderef.cpp"] } }
})JSON");
        write_file(root + "/lint/src/nullderef.cpp",
                   "int main(){ int* p = nullptr; *p = 5; return 0; }\n");
        const auto b3 = run("cd '" + root + "/lint' && '" + g_vcpm +
                            "' build --lint");
        CHECK_MSG(b3.code == 0,
                  "the --lint build succeeds (warnings non-fatal) — got: " +
                      trim(b3.out));
        CHECK_MSG(contains(b3.out, "NullDereference") ||
                      contains(b3.out, "Dereference of null pointer"),
                  "clang-tidy flags the null deref — got: " + trim(b3.out));
    }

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
    test_sanitize();
    test_pch();
    test_unity();
    test_profiles();
    test_modules();
    test_lto_coverage_lint();
    return harness::summary("test_modern_cpp");
}