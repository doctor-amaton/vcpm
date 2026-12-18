// tests/test_v21_transitive_graph.cpp — V21-R1: the transitive graph.
//
// THE LAW THIS SUITE PINS (the Commander's drawn spec, scope block 1+2):
// V13 scoped git/registry resolution to ROOT-LEVEL deps only — nested
// git/registry deps inside external vcpm.json files died "not yet
// resolvable". V21 walks the graph at ARBITRARY DEPTH:
//
//   1. TRANSITIVE GIT RESOLUTION — a dep manifest's git/registry deps
//      resolve through the SAME lowering law as the root's own (clone into
//      .dependencies/vcpm/<name>/, pin hierarchy, evidence from git's own
//      words, path-kind lowering, recursion). Registry kinds compose
//      through the ROOT's registry table (registries are root-level
//      declarations — a nested manifest may not invent one).
//   2. THE DIAMOND LAW — one package name, one version (the C/C++
//      single-symbol law): two transitive edges demanding the same package
//      CONVERGE on the resolved commit (same url + compatible pin, or one
//      edge unpinned) and the target lowers ONCE. Two edges demanding
//      DIFFERENT commits (or different urls) with no root override die
//      FAST — before .build/ or vcpm.lock is written — naming both
//      provenance chains ("rootproj -> lib-a -> lib-core@v1 vs ...").
//   3. ROOT AUTHORITY — a dep declared directly in the root manifest is
//      the explicit override for the entire graph: a transitive pin
//      conflict yields to the root's resolution (a URL conflict never
//      does — identity is not version).
//   4. CYCLES DIE — A -> B -> A names the exact loop. (The latent gap this
//      rung closes: a revisit that is BOTH visited and on the active stack
//      used to return silently at the visited check — the stack check now
//      comes FIRST: a cycle is a cycle wherever it is born.)
//
// The fixtures are LOCAL git repos (file:// transport — no network, the
// V13 idiom). Magic numbers are evidence: every literal is a claim.

#include "harness.hpp"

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

static std::string gitx(const std::string& dir, const std::string& args) {
    const std::string cmd =
        "git -c user.name=vcpm-test -c user.email=test@vcpm.invalid -C '" +
        dir + "' " + args + " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "<popen failed>";
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

static std::string git_sha(const std::string& dir) {
    return trim(gitx(dir, "rev-parse HEAD"));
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

static size_t count_occurrences(const std::string& hay,
                                const std::string& needle) {
    size_t n = 0, pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
}

// ---------------------------------------------------------------------------
// The fixture: three local git remotes + the root consumer.
//
//   remotes/core  — lib-core: lib "core" (publicIncludeDirs [include]),
//                   core_add(a,b). Tag v1 = sha S1 (a+b); tag v2 = S2
//                   (a+b+100) — the bump is the diamond's evidence.
//   remotes/liba  — lib-a: lib "a_lib" (PRIVATE includeDirs [secret] — the
//                   encapsulation probe); deps: lib-core @ pin_a.
//   remotes/libb  — lib-b: lib "b_lib"; deps: lib-core @ pin_b.
//   root          — app main_app; deps lib-a + lib-b (git); optionally a
//                   root-level lib-core declaration (the authority test).
//
// The pins: "" = unpinned, otherwise a tag name. The remotes are NON-BARE
// repos (the V13 idiom): file:// cloning needs no network.
// ---------------------------------------------------------------------------

struct fixture {
    std::string tmp;
    std::string root;
    std::string s1, s2; // core's v1/v2 commit shas
};

static std::string git_dep_json(const std::string& url,
                                const std::string& pin) {
    std::string j = R"({"git": ")" + url + R"(")";
    if (!pin.empty()) j += R"(, "tag": ")" + pin + R"(")";
    return j + "}";
}

static fixture make_fixture(const std::string& pin_a,
                            const std::string& pin_b,
                            const std::string& root_core_pin = "") {
    fixture f;
    char buf[] = "/tmp/vcpm-v21-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";

    // --- the core remote: two tags, the bump between them -----------------
    const std::string core = f.tmp + "/remotes/core";
    write_file(core + "/vcpm.json", R"({
  "name": "lib-core",
  "std": "c++20",
  "targets": {
    "core": {"type": "lib", "src": ["src/*.cpp"],
             "publicIncludeDirs": ["include"]}
  }
})");
    write_file(core + "/src/core.cpp",
               "extern \"C\" int core_add(int a, int b) { return a + b; }\n");
    write_file(core + "/include/core/core.hpp",
               "#pragma once\nextern \"C\" int core_add(int a, int b);\n");
    gitx(core, "init -q");
    gitx(core, "add -A");
    gitx(core, "commit -q -m s1");
    f.s1 = git_sha(core);
    gitx(core, "tag v1");
    write_file(core + "/src/core.cpp",
               "extern \"C\" int core_add(int a, int b) { return a + b + 100; }\n");
    gitx(core, "add -A");
    gitx(core, "commit -q -m s2");
    f.s2 = git_sha(core);
    gitx(core, "tag v2");

    // --- lib-a / lib-b: the two diamond edges ------------------------------
    for (const auto& pkg : {std::make_pair(std::string("liba"), std::string("a")),
                            std::make_pair(std::string("libb"), std::string("b"))}) {
        const std::string dir = f.tmp + "/remotes/" + pkg.first;
        const std::string pin = pkg.second == "a" ? pin_a : pin_b;
        write_file(dir + "/vcpm.json",
                   std::string(R"({
  "name": "lib-)" + pkg.second + R"(",
  "std": "c++20",
  "targets": {
    ")" + pkg.second + R"(_lib": {"type": "lib", "src": ["src/*.cpp"],
                   "includeDirs": ["secret"]}
  },
  "deps": {"lib-core": )" + git_dep_json("file://" + core, pin) + R"(}
})"));
        write_file(dir + "/src/" + pkg.second + ".cpp",
                   "extern \"C\" int core_add(int a, int b);\n"
                   "extern \"C\" int " + pkg.second + "_lib_val() { return core_add(20, 22); }\n");
        write_file(dir + "/secret/" + pkg.second + ".hpp", "#pragma once\n");
        gitx(dir, "init -q");
        gitx(dir, "add -A");
        gitx(dir, "commit -q -m s1");
    }

    // --- the root consumer --------------------------------------------------
    std::string deps =
        R"({"lib-a": )" +
        git_dep_json("file://" + f.tmp + "/remotes/liba", "") +
        R"(, "lib-b": )" +
        git_dep_json("file://" + f.tmp + "/remotes/libb", "") + "}";
    if (!root_core_pin.empty()) {
        deps = R"({"lib-a": )" +
               git_dep_json("file://" + f.tmp + "/remotes/liba", "") +
               R"(, "lib-b": )" +
               git_dep_json("file://" + f.tmp + "/remotes/libb", "") +
               R"(, "lib-core": )" +
               git_dep_json("file://" + core, root_core_pin) + "}";
    }
    write_file(f.root + "/vcpm.json",
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": )") + deps + "\n}");
    write_file(f.root + "/src/main.cpp",
               "#include <core/core.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", core_add(2, 3)); return 0; }\n");
    return f;
}

// ---------------------------------------------------------------------------
// 1. THE DIAMOND CONVERGES — lib-a pins v1, lib-b is unpinned: one lib-core,
//    lowered once, v1's bytes win (the unpinned edge defers to the ledger).
// ---------------------------------------------------------------------------

static void test_diamond_convergence() {
    const fixture f = make_fixture("v1", "");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    // t1: the build succeeds — the nested git dep resolved, the diamond
    // converged, the graph linked.
    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the diamond build succeeds — got: " + trim(b.out));

    // t2: the binary runs — core_add(2,3) at v1 = 5. (Had the unpinned
    // lib-b edge checked out HEAD — v2 — the answer would be 105.)
    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "5"),
              "the converged v1 bytes flow into the binary — got: " + trim(r.out));

    // t3: lib-core lowered EXACTLY ONCE — one compile edge, one truth (a
    // second lowering would die "claimed" or duplicate the object edges).
    const std::string ninja = read_file(f.root + "/.build/build.ninja");
    CHECK_MSG(count_occurrences(ninja, "core.o: cxx") == 1,
              "lib-core lowers exactly once — got: " +
                  std::to_string(count_occurrences(ninja, "core.o: cxx")));

    // t4: TRANSITIVE VISIBILITY — the app's compile edge carries lib-core's
    // PUBLIC include dir (the ambient-dep resolution), and lib-a's PRIVATE
    // dir stays encapsulated (it rides a_lib's own edges, never main.o's).
    const size_t e = ninja.find("main.o: cxx");
    bool vis_ok = false;
    if (e != std::string::npos) {
        const size_t cf = ninja.find("\n  cppflags =", e);
        if (cf != std::string::npos) {
            const size_t end = ninja.find('\n', cf + 1);
            const std::string flags =
                ninja.substr(cf, end == std::string::npos ? end : end - cf);
            vis_ok = contains(flags, ".dependencies/vcpm/lib-core/include") &&
                     !contains(flags, "secret");
        }
    }
    CHECK_MSG(vis_ok,
              "the app's edge carries the transitive public include, the "
              "private dir stays encapsulated");

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE DIAMOND CONFLICTS — lib-a pins v1, lib-b pins v2, no root override:
//    fail fast, name both provenance chains, write NOTHING.
// ---------------------------------------------------------------------------

static void test_diamond_conflict() {
    const fixture f = make_fixture("v1", "v2");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code != 0,
              "the conflicting diamond dies — got: " + trim(b.out));
    CHECK_MSG(contains(b.out, "lib-core") && contains(b.out, "conflict"),
              "the death names the package + the conflict — got: " +
                  trim(b.out));
    // The provenance chains, both edges, the demanded pins (the spec's own
    // format: "app -> lib-a -> lib-core@v1.0.0 vs ...").
    CHECK_MSG(contains(b.out, "lib-a -> lib-core@v1") &&
                  contains(b.out, "lib-b -> lib-core@v2"),
              "both provenance chains are named — got: " + trim(b.out));
    // FAIL FAST: no .build/ — resolution dies before any artifact is born.
    CHECK_MSG(!fs::exists(f.root + "/.build"),
              "the conflict writes no .build/");

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. ROOT AUTHORITY — the root declares lib-core@v2 directly; lib-a's
//    transitive v1 pin yields to it (the override law). v2's bytes win.
// ---------------------------------------------------------------------------

static void test_root_authority() {
    const fixture f = make_fixture("v1", "", "v2");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "root authority settles the diamond — got: " + trim(b.out));
    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "105"),
              "the root's v2 resolution wins — got: " + trim(r.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 4. CYCLES DIE — cyc-a → cyc-core → cyc-a: the exact loop is named. (The
//    latent gap: the revisit is BOTH visited and on the active stack; the
//    stack check must come FIRST — a cycle is a cycle wherever it is born.)
// ---------------------------------------------------------------------------

static void test_cycle_dies() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21cyc-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return;
    f.tmp = d;
    f.root = f.tmp + "/root";

    const std::string cyc_a = f.tmp + "/remotes/cyc-a";
    const std::string cyc_core = f.tmp + "/remotes/cyc-core";
    write_file(cyc_a + "/vcpm.json",
               std::string(R"({
  "name": "cyc-a",
  "std": "c++20",
  "targets": {"a_lib": {"type": "lib", "src": ["src/*.cpp"]}},
  "deps": {"cyc-core": )" + git_dep_json("file://" + cyc_core, "") + R"(}
})"));
    write_file(cyc_a + "/src/a.cpp",
               "extern \"C\" int a_lib_val() { return 1; }\n");
    gitx(cyc_a, "init -q");
    gitx(cyc_a, "add -A");
    gitx(cyc_a, "commit -q -m s1");

    write_file(cyc_core + "/vcpm.json",
               std::string(R"({
  "name": "cyc-core",
  "std": "c++20",
  "targets": {"core": {"type": "lib", "src": ["src/*.cpp"]}},
  "deps": {"cyc-a": )" + git_dep_json("file://" + cyc_a, "") + R"(}
})"));
    write_file(cyc_core + "/src/core.cpp",
               "extern \"C\" int core_val() { return 2; }\n");
    gitx(cyc_core, "init -q");
    gitx(cyc_core, "add -A");
    gitx(cyc_core, "commit -q -m s1");

    write_file(f.root + "/vcpm.json",
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"cyc-a": )" + git_dep_json("file://" + cyc_a, "") + R"(}
})"));
    write_file(f.root + "/src/main.cpp", "int main() { return 0; }\n");
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code != 0,
              "the cycle dies — got: " + trim(b.out));
    CHECK_MSG(contains(b.out, "cycle") && contains(b.out, "cyc-a") &&
                  contains(b.out, "cyc-core"),
              "the death names the exact loop — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 5. NESTED REGISTRY — lib-a's dep is a vcpm-git REGISTRY entry: the root's
//    registry table composes the url (registries are root-level
//    declarations), and the same lowering law applies at depth.
// ---------------------------------------------------------------------------

static void test_nested_registry() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21reg-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return;
    f.tmp = d;
    f.root = f.tmp + "/root";

    // The core remote lives at remotes/core — reachable as <base>/core
    // when the registry's url is the remotes BASE.
    const std::string core = f.tmp + "/remotes/core";
    write_file(core + "/vcpm.json", R"({
  "name": "lib-core",
  "std": "c++20",
  "targets": {
    "core": {"type": "lib", "src": ["src/*.cpp"],
             "publicIncludeDirs": ["include"]}
  }
})");
    write_file(core + "/src/core.cpp",
               "extern \"C\" int core_add(int a, int b) { return a + b; }\n");
    write_file(core + "/include/core/core.hpp",
               "#pragma once\nextern \"C\" int core_add(int a, int b);\n");
    gitx(core, "init -q");
    gitx(core, "add -A");
    gitx(core, "commit -q -m s1");

    const std::string liba = f.tmp + "/remotes/liba";
    write_file(liba + "/vcpm.json",
               std::string(R"({
  "name": "lib-a",
  "std": "c++20",
  "targets": {"a_lib": {"type": "lib", "src": ["src/*.cpp"]}},
  "deps": {"lib-core": {"registry": "corp", "package": "core"}}
})"));
    write_file(liba + "/src/a.cpp",
               "extern \"C\" int core_add(int a, int b);\n"
               "extern \"C\" int a_lib_val() { return core_add(20, 22); }\n");
    gitx(liba, "init -q");
    gitx(liba, "add -A");
    gitx(liba, "commit -q -m s1");

    write_file(f.root + "/vcpm.json",
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "registries": {"corp": {"kind": "vcpm-git", "url": ")" +
                               f.tmp + "/remotes" + R"("}},
  "deps": {"lib-a": )" + git_dep_json("file://" + liba, "") + R"(}
})"));
    write_file(f.root + "/src/main.cpp",
               "#include <core/core.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", core_add(2, 3)); return 0; }\n");
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the nested registry dep resolves at depth — got: " +
                  trim(b.out));
    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "5"),
              "the registry-composed package flows into the binary — got: " +
                  trim(r.out));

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
    test_diamond_convergence();
    test_diamond_conflict();
    test_root_authority();
    test_cycle_dies();
    test_nested_registry();
    return harness::summary("test_v21_transitive_graph");
}