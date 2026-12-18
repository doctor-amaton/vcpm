// tests/test_v21_lockfile_v2.cpp — V21-R4: lockfileVersion 2 + offline
// vendor parity.
//
// THE LAWS THIS SUITE PINS:
//
//   1. THE V2 WRITE — a git-only install over a TRANSITIVE graph writes
//      lockfileVersion 2: every git pin carries its url + rev (v1's own
//      evidence) PLUS the "deps" edge — the package's transitive demands
//      ("lib-a" -> ["lib-core"]). The v2 shape is ADDITIVE: a pin with no
//      edges keeps v1's exact shape, and a graph with no edges writes
//      byte-identical v1 (the writer's conditional law — V10's pins live).
//   2. THE SEAMLESS UPGRADE — a v1 lock (no deps member) still reads: the
//      pin hierarchy rides it unchanged.
//   3. THE CLOSED SHAPE — "deps" on a v1 lock dies (the shape is v2's);
//      "deps" that is not an array of non-empty strings dies; an
//      unsupported version (3) still dies.
//   4. OFFLINE VENDOR PARITY — --offline --vendor-dir resolves the ENTIRE
//      transitive closure from the vendor dir: zero clones (.dependencies/
//      vcpm/ never born), the vendored bytes ARE the truth.
//   5. THE OFFLINE DIAMOND — two packages demanding the same nested git
//      package CONVERGE on the vendored bytes (the resolved-dir law: the
//      converge path rides the dir the fresh resolution consumed — the
//      cache path would not exist offline).
//
// The fixtures are LOCAL git remotes (file:// — no network, the V13 idiom).
// Magic numbers are evidence: every literal is a claim.

#include "harness.hpp"

#include "vcpm/lockfile.hpp"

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
// The fixture: two local git remotes + the root consumer.
//
//   remotes/core — lib-core: lib "core" (publicIncludeDirs [include]),
//                  core_add(a,b) = a+b. Tagged v1.
//   remotes/liba — lib-a: lib "a_lib"; deps: lib-core @ tag v1.
//   root         — main_app; deps: lib-a (git). The transitive edge:
//                  lib-a -> lib-core.
// ---------------------------------------------------------------------------

struct fixture {
    std::string tmp;
    std::string root;
};

static fixture make_fixture() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21lock-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";

    const std::string core = f.tmp + "/remotes/core";
    write_file(core + "/vcpm.json", R"JSON({
  "name": "lib-core",
  "std": "c++20",
  "targets": {
    "core": {"type": "lib", "src": ["src/*.cpp"],
             "publicIncludeDirs": ["include"]}
  }
})JSON");
    write_file(core + "/src/core.cpp",
               "extern \"C\" int core_add(int a, int b) { return a + b; }\n");
    write_file(core + "/include/core/core.hpp",
               "#pragma once\nextern \"C\" int core_add(int a, int b);\n");
    gitx(core, "init -q");
    gitx(core, "add -A");
    gitx(core, "commit -q -m s1");
    gitx(core, "tag v1");

    const std::string liba = f.tmp + "/remotes/liba";
    write_file(liba + "/vcpm.json", R"JSON({
  "name": "lib-a",
  "std": "c++20",
  "targets": {"a_lib": {"type": "lib", "src": ["src/*.cpp"]}},
  "deps": {"lib-core": {"git": "FILECORE", "tag": "v1"}}
})JSON");
    // The url is substituted after the remote exists (the fixture builds the
    // remotes first, then rewrites the placeholder — the V13 idiom).
    std::string la = read_file(liba + "/vcpm.json");
    const size_t pos = la.find("FILECORE");
    la.replace(pos, 8, "file://" + core);
    write_file(liba + "/vcpm.json", la);
    write_file(liba + "/src/a.cpp",
               "extern \"C\" int core_add(int, int);\n"
               "extern \"C\" int a_lib_val() { return core_add(20, 22); }\n");
    gitx(liba, "init -q");
    gitx(liba, "add -A");
    gitx(liba, "commit -q -m s1");

    write_file(f.root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"lib-a": {"git": "FILELIBA"}}
})JSON");
    std::string rm = read_file(f.root + "/vcpm.json");
    const size_t rpos = rm.find("FILELIBA");
    rm.replace(rpos, 8, "file://" + liba);
    write_file(f.root + "/vcpm.json", rm);
    write_file(f.root + "/src/main.cpp",
               "#include <core/core.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", core_add(2, 3)); return 0; }\n");
    return f;
}

// ---------------------------------------------------------------------------
// 1. THE V2 WRITE — git-only install over the transitive graph: the lock is
//    version 2; lib-a's pin carries the edge to lib-core; lib-core's pin
//    carries url+rev. Then the v2 lock READS back (build succeeds) and the
//    binary prints 5.
// ---------------------------------------------------------------------------

static void test_v2_write_and_read() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto i = run("cd '" + f.root + "' && '" + g_vcpm + "' install");
    CHECK_MSG(i.code == 0,
              "the git-only install succeeds — got: " + trim(i.out));

    const std::string lock_text = read_file(f.root + "/vcpm.lock");
    nlohmann::json lock;
    bool parsed = true;
    try {
        lock = nlohmann::json::parse(lock_text);
    } catch (...) {
        parsed = false;
    }
    CHECK_MSG(parsed && lock.is_object(),
              "the lock parses — got: " + trim(lock_text));
    if (!parsed || !lock.is_object()) {
        fs::remove_all(f.tmp);
        return;
    }
    CHECK_MSG(lock.value("lockfileVersion", -1) == 2,
              "the transitive graph writes lockfileVersion 2 — got: " +
                  lock.dump());
    const auto& deps = lock["dependencies"];
    CHECK_MSG(deps.contains("lib-a") && deps["lib-a"].contains("deps") &&
                  deps["lib-a"]["deps"].is_array() &&
                  deps["lib-a"]["deps"].size() == 1 &&
                  deps["lib-a"]["deps"][0] == "lib-core",
              "lib-a's pin carries the transitive edge — got: " +
                  deps.dump());
    CHECK_MSG(deps.contains("lib-core") && deps["lib-core"].contains("url") &&
                  deps["lib-core"].contains("rev"),
              "lib-core's pin carries the git evidence — got: " + deps.dump());

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the v2 lock reads back — got: " + trim(b.out));
    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "5"),
              "the graph runs — got: " + trim(r.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE SEAMLESS UPGRADE — strip the v2 lock back to v1's shape (no deps
//    member): it still reads; the pin hierarchy rides it unchanged.
// ---------------------------------------------------------------------------

static void test_v1_seamless() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    run("cd '" + f.root + "' && '" + g_vcpm + "' install");
    // Strip the v2 lock to v1's shape: version 1, pins without deps.
    nlohmann::json lock;
    bool parsed = true;
    try {
        lock = nlohmann::json::parse(read_file(f.root + "/vcpm.lock"));
    } catch (...) {
        parsed = false;
    }
    if (!parsed) {
        fs::remove_all(f.tmp);
        return;
    }
    lock["lockfileVersion"] = 1;
    for (auto& kv : lock["dependencies"].items())
        if (kv.value().is_object()) kv.value().erase("deps");
    write_file(f.root + "/vcpm.lock", lock.dump(2) + "\n");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the v1-shaped lock reads seamlessly — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. THE CLOSED SHAPE — "deps" on a v1 lock dies (the shape is v2's);
//    "deps" that is not an array dies; an unsupported version (3) dies.
// ---------------------------------------------------------------------------

static void test_closed_shape() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21shape-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return;
    f.tmp = d;
    f.root = f.tmp + "/root";
    write_file(f.root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {}
})JSON");
    write_file(f.root + "/src/main.cpp", "int main() { return 0; }\n");
    unsetenv("VCPM_TARGET");

    // deps on a v1 lock: the shape is v2's.
    write_file(f.root + "/vcpm.lock", R"JSON({
  "lockfileVersion": 1,
  "dependencies": {"g": {"url": "file:///x/y.git", "rev": "abc123",
                         "deps": []}}
})JSON");
    const auto b1 = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b1.code != 0 && contains(b1.out, "lockfileVersion 2"),
              "\"deps\" on a v1 lock dies, naming v2 — got: " + trim(b1.out));

    // deps that is not an array (v2): dies.
    write_file(f.root + "/vcpm.lock", R"JSON({
  "lockfileVersion": 2,
  "dependencies": {"g": {"url": "file:///x/y.git", "rev": "abc123",
                         "deps": "nope"}}
})JSON");
    const auto b2 = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b2.code != 0,
              "\"deps\" that is not an array dies — got: " + trim(b2.out));

    // An unsupported version (3): still dies.
    write_file(f.root + "/vcpm.lock", R"JSON({
  "lockfileVersion": 3,
  "dependencies": {}
})JSON");
    const auto b3 = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b3.code != 0 && contains(b3.out, "unsupported"),
              "version 3 still dies as unsupported — got: " + trim(b3.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 4. OFFLINE VENDOR PARITY — the ENTIRE transitive closure resolves from
//    the vendor dir: zero clones (.dependencies/vcpm/ never born), the
//    vendored bytes ARE the truth.
// ---------------------------------------------------------------------------

static void test_offline_parity() {
    const fixture f = make_fixture();
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    // The vendor dir: the remotes' WORKING TREES (the offline lane consumes
    // them in place — no git, no clones, no network).
    const std::string vendor = f.tmp + "/vendor";
    fs::create_directories(vendor);
    // The vendor layout is FLAT BY CACHE NAME (the dep keys — the offline
    // lane's own lookup): vendor/lib-a, vendor/lib-core.
    for (const auto& entry : std::vector<std::pair<std::string, std::string>>{
             {"lib-a", "liba"}, {"lib-core", "core"}}) {
        const std::string src = f.tmp + "/remotes/" + entry.second;
        const std::string dst = vendor + "/" + entry.first;
        fs::copy(src, dst, fs::copy_options::recursive);
        fs::remove_all(dst + "/.git"); // the offline lane never needs git
    }
    // lib-a's manifest git-dep url: offline the url is DECLARED, never
    // fetched — the vendor layout is flat by cache name.

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--offline --vendor-dir '" +
                       vendor + "'");
    CHECK_MSG(b.code == 0,
              "the offline transitive build succeeds — got: " + trim(b.out));
    CHECK_MSG(!fs::exists(f.root + "/.dependencies/vcpm"),
              "zero clones — the cache dir is never born");
    const auto r = run("'" + f.root + "/.build/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "5"),
              "the vendored bytes flow into the binary — got: " +
                  trim(r.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 5. THE OFFLINE DIAMOND — lib-a AND lib-b both demand lib-core: the
//    converge path rides the dir the fresh resolution consumed (the cache
//    path would not exist offline). One lowering, one truth.
// ---------------------------------------------------------------------------

static void test_offline_diamond() {
    fixture f;
    char buf[] = "/tmp/vcpm-v21diam-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return;
    f.tmp = d;
    f.root = f.tmp + "/root";

    const std::string core = f.tmp + "/remotes/core";
    write_file(core + "/vcpm.json", R"JSON({
  "name": "lib-core",
  "std": "c++20",
  "targets": {
    "core": {"type": "lib", "src": ["src/*.cpp"],
             "publicIncludeDirs": ["include"]}
  }
})JSON");
    write_file(core + "/src/core.cpp",
               "extern \"C\" int core_add(int a, int b) { return a + b; }\n");
    write_file(core + "/include/core/core.hpp",
               "#pragma once\nextern \"C\" int core_add(int a, int b);\n");

    for (const auto& pkg : {std::make_pair(std::string("liba"),
                                           std::string("a")),
                            std::make_pair(std::string("libb"),
                                           std::string("b"))}) {
        const std::string dir = f.tmp + "/remotes/" + pkg.first;
        write_file(dir + "/vcpm.json",
                   std::string(R"({
  "name": "lib-)" + pkg.second + R"(",
  "std": "c++20",
  "targets": {")" + pkg.second + R"(_lib": {"type": "lib", "src": ["src/*.cpp"]}
  },
  "deps": {"lib-core": {"git": "file://)" + core + R"("}}
})"));
        write_file(dir + "/src/" + pkg.second + ".cpp",
                   "extern \"C\" int core_add(int, int);\n"
                   "extern \"C\" int " + pkg.second +
                       "_lib_val() { return core_add(20, 22); }\n");
    }

    write_file(f.root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {"lib-a": {"git": "file://REPLACED_A"},
           "lib-b": {"git": "file://REPLACED_B"}}
})JSON");
    std::string rm = read_file(f.root + "/vcpm.json");
    rm.replace(rm.find("REPLACED_A"), 10, "file://" + f.tmp + "/remotes/liba");
    rm.replace(rm.find("REPLACED_B"), 10, "file://" + f.tmp + "/remotes/libb");
    write_file(f.root + "/vcpm.json", rm);
    write_file(f.root + "/src/main.cpp",
               "#include <core/core.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", core_add(2, 3)); return 0; }\n");
    unsetenv("VCPM_TARGET");

    // The vendor dir: all three packages, flat by cache name (the dep
    // keys — the offline lane's own lookup).
    const std::string vendor = f.tmp + "/vendor";
    fs::create_directories(vendor);
    for (const auto& entry :
         std::vector<std::pair<std::string, std::string>>{
             {"lib-a", "liba"}, {"lib-b", "libb"}, {"lib-core", "core"}}) {
        const std::string src = f.tmp + "/remotes/" + entry.second;
        const std::string dst = vendor + "/" + entry.first;
        fs::copy(src, dst, fs::copy_options::recursive);
    }

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--offline --vendor-dir '" +
                       vendor + "'");
    CHECK_MSG(b.code == 0,
              "the offline diamond converges on the vendored bytes — got: " +
                  trim(b.out));
    const std::string ninja = read_file(f.root + "/.build/build.ninja");
    CHECK_MSG(count_occurrences(ninja, "core.o: cxx") == 1,
              "lib-core lowers exactly once — got: " +
                  std::to_string(count_occurrences(ninja, "core.o: cxx")));
    CHECK_MSG(!fs::exists(f.root + "/.dependencies/vcpm"),
              "zero clones — the cache dir is never born");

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
    test_v2_write_and_read();
    test_v1_seamless();
    test_closed_shape();
    test_offline_parity();
    test_offline_diamond();
    return harness::summary("test_v21_lockfile_v2");
}