// tests/test_v21_topological.cpp — V21-R3: topological lowering &
// transitive visibility.
//
// THE LAW THIS SUITE PINS: the ambient lib order is the LINK LINE's order,
// and the linker scans left-to-right: a member pulled from an archive can
// only be resolved by archives AFTER it. Merge order (alphabetical-ish
// dep-map order) is NOT topological order — the verified pain: lib-a and
// lib-b both depend on lib-core, root main calls BOTH libs' entry points,
// but only lib-b references core_add: the scan pulls b.o from libb_lib.a
// AFTER libcore.a was already scanned (nothing had demanded core.o yet) —
// "undefined reference to core_add", the classic static-link order trap.
// V21-R3: the merger's ambient order becomes TOPOLOGICAL — every package's
// archives come BEFORE the archives they reference (dependents first),
// deterministic (merge-order tiebreak — V15's order law untouched where
// no cross-edges exist).
//
// THE FIXTURE (the recon, verbatim): core (lib "core", public include),
// lib-a (a_lib_val = 42 — NO core reference, the one-sided trap; PRIVATE
// includeDirs ["secret"] — the encapsulation probe), lib-b (b_lib_val =
// core_add(30,40) = 70 — the cross-reference), root main calls both: the
// sum 112 is the evidence. All path-kind — no git in this rung's story.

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
// The fixture: the verified recon, verbatim.
// ---------------------------------------------------------------------------

struct fixture {
    std::string tmp;
    std::string root;
};

static fixture make_fixture() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21topo-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";

    write_file(f.tmp + "/core/vcpm.json", R"JSON({
  "name": "lib-core",
  "std": "c++20",
  "targets": {
    "core": {"type": "lib", "src": ["src/*.cpp"],
             "publicIncludeDirs": ["include"]}
  }
})JSON");
    write_file(f.tmp + "/core/src/core.cpp",
               "extern \"C\" int core_add(int a, int b) { return a + b; }\n");
    write_file(f.tmp + "/core/include/core/core.hpp",
               "#pragma once\nextern \"C\" int core_add(int a, int b);\n");

    write_file(f.tmp + "/liba/vcpm.json", R"JSON({
  "name": "lib-a",
  "std": "c++20",
  "targets": {
    "a_lib": {"type": "lib", "src": ["src/*.cpp"],
              "includeDirs": ["secret"]}
  },
  "deps": {"lib-core": {"path": "../core"}}
})JSON");
    write_file(f.tmp + "/liba/src/a.cpp",
               "extern \"C\" int a_lib_val() { return 42; }\n");
    write_file(f.tmp + "/liba/secret/a.hpp", "#pragma once\n");

    write_file(f.tmp + "/libb/vcpm.json", R"JSON({
  "name": "lib-b",
  "std": "c++20",
  "targets": {"b_lib": {"type": "lib", "src": ["src/*.cpp"]}},
  "deps": {"lib-core": {"path": "../core"}}
})JSON");
    write_file(f.tmp + "/libb/src/b.cpp",
               "extern \"C\" int core_add(int, int);\n"
               "extern \"C\" int b_lib_val() { return core_add(30, 40); }\n");

    write_file(f.root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"lib-a": {"path": "../liba"}, "lib-b": {"path": "../libb"}}
})JSON");
    write_file(f.root + "/src/main.cpp",
               "extern \"C\" int a_lib_val();\n"
               "extern \"C\" int b_lib_val();\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", a_lib_val() + "
               "b_lib_val()); return 0; }\n");
    return f;
}

// ---------------------------------------------------------------------------
// 1. THE BUILD SURVIVES — the one-sided cross-reference resolves: the
//    topological order puts both dependents BEFORE lib-core's archive.
//    (RED today: "undefined reference to core_add" — the merge order
//    scanned libcore.a before libb_lib.a was ever pulled.)
// ---------------------------------------------------------------------------

static void test_build_survives() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the topological link order survives the one-sided "
              "cross-reference — got: " +
                  trim(b.out));

    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "112"),
              "both entry points flow into the binary (42+70) — got: " +
                  trim(r.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE LINK LINE IS TOPOLOGICAL — both dependent archives precede the
//    shared dependency's archive (the linker's left-to-right law).
// ---------------------------------------------------------------------------

static void test_link_line_is_topological() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    const std::string ninja = read_file(f.root + "/.build/build.ninja");

    const size_t link = ninja.find("build .build/bin/main_app: link");
    std::string line;
    if (link != std::string::npos) {
        const size_t e = ninja.find('\n', link);
        line = ninja.substr(link, e == std::string::npos ? e : e - link);
    }
    const size_t pa = line.find("liba_lib.a");
    const size_t pb = line.find("libb_lib.a");
    const size_t pc = line.find("libcore.a");
    CHECK_MSG(pa != std::string::npos && pb != std::string::npos &&
                  pc != std::string::npos && pa < pc && pb < pc,
              "both dependents precede the shared dependency on the link "
              "line — got: " +
                  line);

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. THE DIAMOND DEDUPS — lib-core lowers EXACTLY ONCE (one compile edge,
//    one archive — the two transitive demands converge, V21-R1's law
//    visible at the emitter).
// ---------------------------------------------------------------------------

static void test_diamond_lowers_once() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    const std::string ninja = read_file(f.root + "/.build/build.ninja");

    CHECK_MSG(count_occurrences(ninja, "core.o: cxx") == 1,
              "lib-core lowers exactly once — got: " +
                  std::to_string(count_occurrences(ninja, "core.o: cxx")));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 4. TRANSITIVE VISIBILITY + ENCAPSULATION — the app's compile edge carries
//    lib-core's PUBLIC include dir (two levels down: app → lib-a →
//    lib-core), and lib-a's PRIVATE dir stays encapsulated.
// ---------------------------------------------------------------------------

static void test_visibility_and_encapsulation() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    const std::string ninja = read_file(f.root + "/.build/build.ninja");

    const size_t e = ninja.find("main.o: cxx");
    bool vis_ok = false, enc_ok = false;
    if (e != std::string::npos) {
        const size_t cf = ninja.find("\n  cppflags =", e);
        if (cf != std::string::npos) {
            const size_t end = ninja.find('\n', cf + 1);
            const std::string flags =
                ninja.substr(cf, end == std::string::npos ? end : end - cf);
            vis_ok = contains(flags, "../core/include");
            enc_ok = !contains(flags, "secret");
        }
    }
    CHECK_MSG(vis_ok,
              "the app's edge carries the transitive public include — "
              "got: " +
                  ninja.substr(ninja.find("main.o: cxx"), 200));
    CHECK_MSG(enc_ok,
              "the dep's private include dir stays encapsulated — got: " +
                  ninja.substr(ninja.find("main.o: cxx"), 200));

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
    test_build_survives();
    test_link_line_is_topological();
    test_diamond_lowers_once();
    test_visibility_and_encapsulation();
    return harness::summary("test_v21_topological");
}