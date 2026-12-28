// tests/test_when_fold.cpp — the when-block fold on DEP
// manifests.
//
// THE LAW THIS SUITE PINS: the when-block fold was built for the ROOT's own
// targets (merge_when_blocks — src/defines/systemLibs/asm_flags/deps
// channels). A DEP manifest's when-blocks were validated but NEVER folded
// at the right time or in the right coordinates: the generate-time fold
// ran after the merge, so the folded src patterns rode in DEP coordinates
// (the root's glob could never find them — the RED's own death named it).
// Folds the dep's blocks AT MERGE TIME, under the root's platform
// identity, through ONE law (merge_when_blocks) — the folded src then
// rides law 1's coordinate rewrite like any other, and the block is
// CONSUMED (the generate-time root fold must not fold it twice).
//
// THE FIXTURE'S HONESTY: the platform-specific sources live OUTSIDE the
// dep's src glob (dep/linux/, dep/windows/) — a glob that already matched
// them would make every check below a lie (win_only would ride via the
// glob, not the block). The magic number 101 is evidence: 1 (dep_math) +
// 100 (linux_extra — the folded src, this box's own "linux" word).
//
// DEFERRED (awaits a shim fixture, not this suite): the deps channel of a
// folded block — when-block deps are VCPKG-CHANNEL string specs
// only ("source-form deps inside when blocks are a future law — a future
// failing test demands them"); a path-dep fold is unrepresentable, and a
// vcpkg-channel fold needs the recording fake-vcpkg shim to prove the
// install/build parity. The channel rides merge_when_blocks unchanged.

#include "harness.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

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
    int status = pclose(p); // pclose RETURNS the wait status
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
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

static size_t count_occurrences(const std::string& hay,
                                const std::string& needle) {
    size_t n = 0, pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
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

// ---------------------------------------------------------------------------
// The fixture: root + the path dep with the when-blocks.
//
//   dep/  — dep-math: lib "dep_math" (src src/*.cpp — math.cpp ONLY; the
//           platform-specific sources live OUTSIDE the glob's domain:
//           dep/linux/linux_extra.cpp, dep/windows/win_only.cpp), when:
//           os linux   -> src linux/linux_extra.cpp + defines DEP_LINUX=1
//                         (MATCHES this box — uname's own words)
//           os windows -> src windows/win_only.cpp (NEVER rides)
//   root/ — main_app calls dep_math_val() (1) + linux_extra_val() (100):
//           the sum 101 is the folded graph's evidence.
// ---------------------------------------------------------------------------

struct fixture {
    std::string tmp;
    std::string root;
};

static fixture make_fixture() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21fold-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";

    // --- the dep: the when-block carrier -----------------------------------
    // The matching block rides the HOST's own os word (uname's own answer
    // — vcpm's predicate axis); "linux" hardcoded folds NOTHING on a Mac.
    // The linux/ DIRECTORY name is a path, not a predicate — it rides
    // unchanged.
    write_file(f.tmp + "/dep/vcpm.json",
               std::string(R"JSON({
  "name": "dep-math",
  "std": "c++20",
  "targets": {
    "dep_math": {"type": "lib", "src": ["src/*.cpp"],
                 "publicIncludeDirs": ["include"],
                 "when": [
                   {"os": [")JSON") + harness::host_os_word() +
               R"JSON("],
                    "src": ["linux/linux_extra.cpp"],
                    "defines": ["DEP_LINUX=1"]},
                   {"os": ["windows"],
                    "src": ["windows/win_only.cpp"]}
                 ]}
  },
  "deps": {}
})JSON");
    write_file(f.tmp + "/dep/src/math.cpp",
               "extern \"C\" int dep_math_val() { return 1; }\n");
    write_file(f.tmp + "/dep/linux/linux_extra.cpp",
               "extern \"C\" int linux_extra_val() { return 100; }\n");
    write_file(f.tmp + "/dep/windows/win_only.cpp",
               "extern \"C\" int win_only_val() { return 200; }\n");
    write_file(f.tmp + "/dep/include/dep_math.hpp", "#pragma once\n");

    // --- the root consumer ---------------------------------------------------
    write_file(f.root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"dep-math": {"path": "../dep"}}
})JSON");
    write_file(f.root + "/src/main.cpp",
               "extern \"C\" int dep_math_val();\n"
               "extern \"C\" int linux_extra_val();\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", dep_math_val() + "
               "linux_extra_val()); return 0; }\n");
    return f;
}

// ---------------------------------------------------------------------------
// 1. THE FOLDED SRC RIDES — in ROOT coordinates. The matching block's
//    linux/linux_extra.cpp lowers through law 1's rewrite
//    ("../dep/linux/..."); the binary prints 101 — the folded bytes flow.
// ---------------------------------------------------------------------------

static void test_folded_src_rides() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the dep's when-block folds and the build succeeds — got: " +
                  trim(b.out));

    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "101"),
              "the folded src flows into the binary (1+100) — "
              "got: " +
                  trim(r.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE COORDINATE LAW — the folded input rides in root coordinates
//    ("../dep/linux/linux_extra.cpp"), exactly ONCE (the block is consumed
//    at merge time — the generate-time root fold must not fold it twice).
// ---------------------------------------------------------------------------

static void test_coordinates_and_single_fold() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    const std::string ninja = read_file(f.root + "/.build/build.ninja");

    CHECK_MSG(contains(ninja, "../dep/linux/linux_extra.cpp"),
              "the folded src rides in root coordinates — got: " + ninja);
    CHECK_MSG(count_occurrences(ninja, "linux_extra.o: cxx") == 1,
              "the folded block rides EXACTLY once (consumed at merge) — "
              "got: " +
                  std::to_string(count_occurrences(ninja, "linux_extra.o: cxx")));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. THE NON-MATCHING BLOCK NEVER RIDES + THE DEFS CHANNEL — win_only.cpp
//    is absent from the graph (windows is not this box's word); DEP_LINUX=1
//    rides the dep's compile edge (the defines channel, the precedent).
// ---------------------------------------------------------------------------

static void test_predicate_and_defines_channels() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    const std::string ninja = read_file(f.root + "/.build/build.ninja");

    CHECK_MSG(!contains(ninja, "win_only"),
              "the non-matching block never rides — got: " + ninja);
    CHECK_MSG(contains(ninja, "DEP_LINUX=1"),
              "the folded defines ride the dep's edge — got: " + ninja);

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_folded_src_rides();
    test_coordinates_and_single_fold();
    test_predicate_and_defines_channels();
    return harness::summary("test_when_fold");
}