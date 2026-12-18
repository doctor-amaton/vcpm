// tests/test_v11_compdb.cpp — V11: LSP & IDE integration (compile_commands.json)
//
// The laws pinned here, each a claim the implementation must honor:
//   1. SHAPE — `vcpm compdb` produces .build/compile_commands.json: a JSON
//      array of {arguments, directory, file} entries. No "command", no
//      "output": `arguments` is the quote-aware split of the compile line.
//   2. NORMALIZATION — `file` and `directory` are absolute; the -MMD/-MF
//      depfile tokens are stripped; semantic flags (-std, -D, -I) survive
//      verbatim. The DB is the build graph, minus build-system debris.
//   3. PROPAGATION — a lib's publicIncludeDirs ride its consumers' TU
//      entries as -I flags: the DB mirrors the REAL compile line, not a
//      wish. If ninja knows it, compdb shows it.
//   4. DETERMINISM — byte-stable across runs AND across entry points:
//      the DB born from `vcpm build` is byte-identical to `vcpm compdb`.
//      ONE LAW, EVERY ENTRY.
//   5. AUTOMATIC — every path that emits build.ninja (build/test/run/
//      compdb) emits the DB; the DB is born even when the build FAILS
//      (it is a graph query, not a compile product).
//   6. LINK — `vcpm compdb --link` places a RELATIVE symlink at the
//      project root (the universal clangd/VS Code/Neovim convention);
//      idempotent; a regular file in the way is an honest error, never
//      clobbered (sacred law: the tool does not eat user data).
//   7. GUARDS — missing manifest exits 1; uninstalled deps exit 1 with
//      the same honesty as the build path; unknown flags are rejected.
//   8. ORACLE — clangd --check on a fixture TU exits 0 with the DB
//      (gated on clangd discovery; the DB filename is part of the law).
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/wait.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house style, same as the other suites)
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

static std::string read_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v11compdb-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

static bool have_prog(const std::string& prog) {
    return run("command -v " + prog).code == 0;
}

// The standard V11 fixture: one lib (with publicIncludeDirs), one app with a
// nested TU (path normalization), one test target, one top-level define.
static const char* k_std_manifest = R"MANIFEST({
  "name": "v11proj",
  "std": "c++20",
  "warnings": true,
  "defines": ["V11_PROBE=1"],
  "targets": {
    "mylib": {
      "type": "lib",
      "src": ["src/lib.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "myapp": {
      "type": "app",
      "src": ["src/app.cpp", "src/sub/deep.cpp"],
      "includeDirs": ["src"],
      "deps": ["mylib"]
    },
    "mytest": {
      "type": "test",
      "src": ["src/test_main.cpp"],
      "includeDirs": ["src"],
      "deps": ["mylib"]
    }
  },
  "scripts": {
    "test": "./.build/bin/mytest"
  }
})MANIFEST";

// Writes the standard fixture sources + the given manifest; returns the root.
static std::string write_project(
    const std::string& name, const std::string& manifest_json,
    const std::vector<std::pair<std::string, std::string>>& extra_files = {}) {
    fs::path root = fs::path(g_tmp) / name;
    fs::remove_all(root); // only ever a child of our own mkdtemp dir
    write_file((root / "include" / "lib.hpp").string(),
               "#pragma once\ninline int v11_lib_answer() { return 42; }\n");
    write_file((root / "src" / "lib.cpp").string(),
               "#include \"lib.hpp\"\nint v11_lib_marker = v11_lib_answer();\n");
    write_file((root / "src" / "app.cpp").string(),
               "#include \"lib.hpp\"\n#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", v11_lib_answer()); return 0; }\n");
    write_file((root / "src" / "sub" / "deep.cpp").string(),
               "#include \"lib.hpp\"\nint v11_deep_marker = v11_lib_answer();\n");
    write_file((root / "src" / "test_main.cpp").string(),
               "#include \"lib.hpp\"\n#include <cassert>\n"
               "int main() { assert(v11_lib_answer() == 42); return 0; }\n");
    for (const auto& [rel, contents] : extra_files)
        write_file((root / rel).string(), contents);
    write_file((root / "vcpm.json").string(), manifest_json);
    return root.string();
}

// Parses the DB file at <root>/.build/compile_commands.json; CHECKs validity.
static nlohmann::json read_db(const std::string& root) {
    const fs::path db = fs::path(root) / ".build" / "compile_commands.json";
    const std::string text = read_bytes(db);
    if (text.empty()) {
        CHECK_MSG(false, "DB file exists and is non-empty: " + db.string());
        return nlohmann::json();
    }
    try {
        return nlohmann::json::parse(text);
    } catch (const std::exception& e) {
        CHECK_MSG(false, std::string("DB parses as JSON: ") + e.what());
        return nlohmann::json();
    }
}

// Finds the DB entry whose `file` ends with <stem>; null json if absent.
static nlohmann::json entry_for(const nlohmann::json& db, const std::string& stem) {
    if (!db.is_array()) return nlohmann::json();
    for (const auto& e : db) {
        if (!e.contains("file")) continue;
        if (fs::path(e["file"].get<std::string>()).filename() == stem) return e;
    }
    return nlohmann::json();
}

static bool has_token(const nlohmann::json& e, const std::string& tok) {
    if (!e.contains("arguments") || !e["arguments"].is_array()) return false;
    for (const auto& a : e["arguments"])
        if (a.is_string() && a.get<std::string>() == tok) return true;
    return false;
}

// ---------------------------------------------------------------------------
// 1+2. SHAPE & NORMALIZATION
// ---------------------------------------------------------------------------

static void test_compdb_shape_and_normalization() {
    const std::string root = write_project("shape", k_std_manifest);
    const auto r = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r.code, 0);

    const auto db = read_db(root);
    CHECK_MSG(db.is_array(), "DB is a JSON array");
    if (!db.is_array()) return;

    // Four TUs in the fixture: app.cpp, sub/deep.cpp, lib.cpp, test_main.cpp.
    CHECK_EQ(db.size(), (size_t)4);

    const std::string root_abs = fs::canonical(root).string();
    for (const auto& e : db) {
        // Exactly three keys: arguments, directory, file. No command, no output.
        CHECK_MSG(e.is_object(), "entry is an object");
        CHECK_MSG(e.contains("arguments") && e["arguments"].is_array(),
                  "entry has an arguments array");
        CHECK_MSG(e.contains("directory") && e["directory"].is_string(),
                  "entry has a directory string");
        CHECK_MSG(e.contains("file") && e["file"].is_string(),
                  "entry has a file string");
        CHECK_MSG(!e.contains("command") && !e.contains("output"),
                  "entry has no command/output debris");

        const std::string dir = e["directory"].get<std::string>();
        const std::string file = e["file"].get<std::string>();
        CHECK_MSG(!dir.empty() && dir[0] == '/', "directory is absolute");
        CHECK_MSG(!file.empty() && file[0] == '/', "file is absolute");
        CHECK_MSG(fs::path(file).is_absolute() &&
                      fs::exists(fs::path(file)),
                  "file points at a real source file");
        CHECK_EQ(dir, root_abs);

        for (const auto& a : e["arguments"]) {
            CHECK_MSG(a.is_string(), "every argument token is a string");
            const auto s = a.get<std::string>();
            CHECK_MSG(s != "-MMD", "-MMD depfile flag is stripped");
            CHECK_MSG(s != "-MF", "-MF depfile flag is stripped");
            CHECK_MSG(s.rfind("-MF", 0) != 0,
                      "no -MF<joined> token survives");
        }
    }

    // Semantic flags survive: -std, -D defines, -I includes.
    const auto app = entry_for(db, "app.cpp");
    CHECK_MSG(!app.is_null(), "app.cpp entry exists");
    if (!app.is_null()) {
        CHECK(has_token(app, "-std=c++20"));
        CHECK(has_token(app, "-DV11_PROBE=1"));
        CHECK(has_token(app, "-Isrc"));
    }

    // Stable sort by absolute file path: app.cpp < lib.cpp < sub/deep.cpp <
    // test_main.cpp.
    std::vector<std::string> files;
    for (const auto& e : db) files.push_back(e["file"].get<std::string>());
    CHECK(std::is_sorted(files.begin(), files.end()));
}

// ---------------------------------------------------------------------------
// 3. PROPAGATION — publicIncludeDirs ride consumers; the DB mirrors the graph
// ---------------------------------------------------------------------------

static void test_public_include_dirs_propagate() {
    const std::string root = write_project("propagate", k_std_manifest);
    const auto r = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r.code, 0);

    const auto db = read_db(root);
    if (!db.is_array()) return;
    CHECK_EQ(db.size(), (size_t)4);

    // mylib's publicIncludeDirs (["include"]) must appear as -Iinclude in the
    // app and test TU entries — that is what makes clangd resolve lib.hpp.
    for (const char* stem : {"app.cpp", "test_main.cpp", "deep.cpp"}) {
        const auto e = entry_for(db, stem);
        CHECK_MSG(!e.is_null(), std::string(stem) + " entry exists");
        if (!e.is_null()) CHECK_MSG(has_token(e, "-Iinclude"),
                                     std::string(stem) +
                                         " carries the lib's public include dir");
    }
    // The lib's own TU does NOT get -Isrc (its own includeDirs are empty).
    const auto lib = entry_for(db, "lib.cpp");
    if (!lib.is_null()) CHECK_MSG(!has_token(lib, "-Isrc"),
                                  "lib TU carries no app-only include dir");
}

// ---------------------------------------------------------------------------
// 4. DETERMINISM — byte-stable across runs and entry points
// ---------------------------------------------------------------------------

static void test_compdb_is_deterministic() {
    const std::string root = write_project("determinism", k_std_manifest);

    const auto r1 = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r1.code, 0);
    const std::string bytes1 = read_bytes(fs::path(root) / ".build" /
                                          "compile_commands.json");

    const auto r2 = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r2.code, 0);
    const std::string bytes2 = read_bytes(fs::path(root) / ".build" /
                                          "compile_commands.json");
    CHECK_EQ(bytes1, bytes2);

    // ONE LAW, EVERY ENTRY: the DB born from a real build is byte-identical
    // to the explicit verb's DB. Same graph, same bytes.
    const auto rb = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_EQ(rb.code, 0);
    const std::string bytes3 = read_bytes(fs::path(root) / ".build" /
                                          "compile_commands.json");
    CHECK_EQ(bytes1, bytes3);
}

// ---------------------------------------------------------------------------
// 5. AUTOMATIC — build/test emit the DB without being asked; the DB is born
//    even when the build fails
// ---------------------------------------------------------------------------

static void test_build_emits_db_automatically() {
    const std::string root = write_project("auto", k_std_manifest);

    fs::remove_all(fs::path(root) / ".build");
    const auto rb = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_EQ(rb.code, 0);
    CHECK(fs::exists(fs::path(root) / ".build" / "compile_commands.json"));
    const auto db = read_db(root);
    CHECK_MSG(db.is_array() && db.size() == (size_t)4,
              "build-emitted DB holds all four TUs");

    // vcpm test goes through the same execute() pipeline: DB reborn.
    fs::remove_all(fs::path(root) / ".build");
    const auto rt = run("cd " + root + " && " + g_vcpm + " test");
    CHECK_EQ(rt.code, 0);
    CHECK(fs::exists(fs::path(root) / ".build" / "compile_commands.json"));
}

static void test_db_born_when_build_fails() {
    // A fixture whose app deliberately fails to compile: the DB must still be
    // born (it is a graph query, produced before ninja ever runs).
    const std::string root =
        write_project("broken", k_std_manifest,
                     {{"src/broken.cpp", "#error boom\n"}});
    // Wire the broken TU into the app target.
    {
        std::ifstream in(fs::path(root) / "vcpm.json");
        std::ostringstream ss;
        ss << in.rdbuf();
        auto m = nlohmann::json::parse(ss.str());
        m["targets"]["myapp"]["src"].push_back("src/broken.cpp");
        write_file((fs::path(root) / "vcpm.json").string(), m.dump(2));
    }

    const auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK(r.code != 0); // the build honestly fails

    const auto db = read_db(root);
    CHECK_MSG(db.is_array() && db.size() == (size_t)5,
              "failed build still births the full DB (five TUs now)");
    if (db.is_array())
        CHECK(!entry_for(db, "broken.cpp").is_null());
}

// ---------------------------------------------------------------------------
// 6. LINK — relative symlink, idempotent, never clobbers a regular file
// ---------------------------------------------------------------------------

static void test_compdb_link() {
    const std::string root = write_project("link", k_std_manifest);

    const auto r1 = run("cd " + root + " && " + g_vcpm + " compdb --link");
    CHECK_EQ(r1.code, 0);
    const fs::path link = fs::path(root) / "compile_commands.json";
    CHECK_MSG(fs::is_symlink(link), "--link places a symlink at the root");
    if (fs::is_symlink(link))
        CHECK_EQ(fs::read_symlink(link).string(),
                 std::string(".build/compile_commands.json"));
    // The symlink reads as the DB itself.
    CHECK_EQ(read_bytes(link), read_bytes(fs::path(root) / ".build" /
                                           "compile_commands.json"));

    // Idempotent: a second run keeps the same contract.
    const auto r2 = run("cd " + root + " && " + g_vcpm + " compdb --link");
    CHECK_EQ(r2.code, 0);
    CHECK_MSG(fs::is_symlink(link), "--link is idempotent");

    // Sacred law: a REGULAR FILE in the way is an honest error, never clobbered.
    // (Drop the symlink vcpm made first — planting "through" it would just
    // rewrite the DB it points at, testing nothing.)
    fs::remove(link);
    write_file(link.string(), "DO NOT CLOBBER");
    const auto r3 = run("cd " + root + " && " + g_vcpm + " compdb --link");
    CHECK(r3.code != 0);
    CHECK_EQ(read_bytes(link), std::string("DO NOT CLOBBER"));

    // The plain verb (no --link) still succeeds with a file in the way: the
    // collision is the link's problem, not the DB's.
    const auto r4 = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r4.code, 0);
}

// ---------------------------------------------------------------------------
// 7. GUARDS — empty project, missing manifest, unknown flag, deps guard
// ---------------------------------------------------------------------------

static void test_compdb_empty_project() {
    const std::string root = write_project("empty", R"MANIFEST({
  "name": "empty"
})MANIFEST");
    const auto r = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r.code, 0);
    const auto db = read_db(root);
    CHECK_MSG(db.is_array() && db.empty(),
              "zero compile targets birth an empty array DB");
}

static void test_compdb_missing_manifest() {
    const std::string root = (fs::path(g_tmp) / "nomani").string();
    fs::create_directories(root);
    const auto r = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK(r.code != 0);
    CHECK(r.out.find("cannot open manifest") != std::string::npos);
}

static void test_compdb_unknown_flag() {
    const std::string root = write_project("flag", k_std_manifest);
    const auto r = run("cd " + root + " && " + g_vcpm + " compdb --bogus-flag");
    CHECK(r.code != 0);
    CHECK(r.out.find("unknown") != std::string::npos);
    // No DB was promised by a failed invocation... and none should exist:
    CHECK(!fs::exists(fs::path(root) / ".build" / "compile_commands.json"));
}

static void test_compdb_deps_guard() {
    // Top-level deps are the vcpkg channel: uninstalled deps must fail the
    // same way the build path fails — honest diagnostic, nonzero exit.
    std::ifstream unused;
    (void)unused;
    auto m = nlohmann::json::parse(k_std_manifest);
    m["deps"]["nonexistent-v11-dep"] = "*";
    const std::string root = write_project("depsguard", m.dump(2));

    const auto r = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK(r.code != 0);
    CHECK(r.out.find("nothing is installed") != std::string::npos);
}

static void test_compdb_manifest_positional() {
    // The lenient contract (same as cmd_install): the first non-flag token is
    // the manifest path; the DB lands beside it, in <manifest>/..//.build.
    const std::string root = write_project("positional", k_std_manifest);
    const auto r = run("cd " + g_tmp + " && " + g_vcpm + " compdb " +
                       root + "/vcpm.json");
    CHECK_EQ(r.code, 0);
    const auto db = read_db(root);
    CHECK_MSG(db.is_array() && db.size() == (size_t)4,
              "positional manifest path births the DB beside it");
    if (db.is_array() && !db.empty())
        CHECK_EQ(db[0]["directory"].get<std::string>(),
                 fs::canonical(root).string());
}

// ---------------------------------------------------------------------------
// version pin — the milestone stamps itself
// ---------------------------------------------------------------------------

static void test_version_pinned() {
    const auto r = run(g_vcpm + " --version");
    CHECK_EQ(r.code, 0);
    CHECK_EQ(trim(r.out), std::string("vcpm 0.15.59"));
}

// ---------------------------------------------------------------------------
// 8. ORACLE — clangd lights up on the DB (gated on discovery)
// ---------------------------------------------------------------------------

static void test_compdb_clangd_check() {
    if (!have_prog("clangd")) {
        std::printf("  (clangd not on PATH — oracle test skipped)\n");
        return;
    }
    const std::string root = write_project("clangd", k_std_manifest);
    const auto r = run("cd " + root + " && " + g_vcpm + " compdb");
    CHECK_EQ(r.code, 0);

    // app.cpp includes lib.hpp from the lib's publicIncludeDirs: with the DB
    // in hand, clangd must resolve it. Exit 0 = clean (the probed law).
    const auto c = run("cd " + root + " && clangd " +
                       "--compile-commands-dir=" + root + "/.build " +
                       "--check=" + root + "/src/app.cpp");
    CHECK_MSG(c.code == 0,
              "clangd --check exits 0 with the vcpm DB (got " +
                  std::to_string(c.code) + "): " + trim(c.out));
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // The CLI path must be ABSOLUTE: fixtures cd into /tmp roots, where a
        // relative "build/vcpm" would vanish (house idiom, every suite).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_v11_compdb");

    test_compdb_shape_and_normalization();
    test_public_include_dirs_propagate();
    test_compdb_is_deterministic();
    test_build_emits_db_automatically();
    test_db_born_when_build_fails();
    test_compdb_link();
    test_compdb_empty_project();
    test_compdb_missing_manifest();
    test_compdb_unknown_flag();
    test_compdb_deps_guard();
    test_compdb_manifest_positional();
    test_version_pinned();
    test_compdb_clangd_check();

    return harness::summary("test_v11_compdb");
}