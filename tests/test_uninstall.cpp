// tests/test_uninstall.cpp — uninstall, VCPM_PREFIX, RPATH
//
// The laws pinned here, each a claim the implementation must honor:
//   1. UNINSTALL — `vcpm uninstall --prefix <dir> [vcpm.json]` is
//      receipt-driven: every file whose on-disk SHA-256 MATCHES the receipt
//      is removed; a TAMPERED file (hash mismatch) is KEPT (we delete only
//      what we can prove is ours), a warning names it, the exit is nonzero,
//      and the receipt survives so the uninstall can be retried. FOREIGN
//      files dropped into staged dirs survive and block their directory's
//      pruning. Empty dirs are pruned bottom-up, never above the prefix
//      root (the prefix itself always survives). A second uninstall — or
//      any uninstall with no receipt — is an honest error, never a silent
//      success (a wrong prefix must not fake a win).
//   2. VCPM_PREFIX — the env var is staging intent: bare `vcpm install`
//      with VCPM_PREFIX set and an install block declared stages to the
//      env dir; the --prefix FLAG beats the env; an EMPTY env is unset.
//      The asymmetry: an env var can NEVER turn a successful bare
//      install (deps-only contract) into an error — a manifest without an
//      install block + VCPM_PREFIX set keeps its deps-only contract,
//      while --prefix on such a manifest remains an honest error.
//   3. RPATH — when the install block declares a shared lib target, every
//      app that links it carries `-Wl,-rpath,$ORIGIN/../lib` (ON TOP of
//      the build-tree's $ORIGIN): readelf -d shows it, and the STAGED app
//      runs with LD_LIBRARY_PATH stripped — the symbol resolves through
//      the staged lib/ via RPATH alone. A manifest without an install
//      block gets $ORIGIN only (the build-tree law, unchanged).
//   4. FLAG LAW — unknown `--` flags die with "unknown" (same law as
//      install/compdb); no prefix at all (no flag, no env) is an honest
//      error naming both escape hatches.
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include "vcpm/sha256.hpp"

#include <nlohmann/json.hpp>

#include <sys/wait.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house style)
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

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v12r2-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// The standard fixture: a shared lib (the RPATH star), a static lib
// with public headers, an app linking the shared lib, one asset, and the
// install block declaring it all.
static const char* k_r2_manifest = R"MANIFEST({
  "name": "v12r2proj",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "sharedlib": {
      "type": "lib",
      "linkage": "shared",
      "src": ["src/sharedlib.cpp"]
    },
    "mylib": {
      "type": "lib",
      "src": ["src/lib.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "myapp": {
      "type": "app",
      "src": ["src/app.cpp"],
      "deps": ["sharedlib"]
    }
  },
  "install": {
    "targets": ["myapp", "sharedlib", "mylib"],
    "assets": [
      { "from": "data/*.txt", "to": "share/v12r2proj/data" }
    ]
  }
})MANIFEST";

// A fixture root with the standard sources + manifest. Returns the root.
static std::string make_project(const std::string& manifest_text) {
    const std::string root = make_tmpdir();
    if (root.empty()) return root;
    write_file(root + "/vcpm.json", manifest_text);
    write_file(root + "/src/sharedlib.cpp",
               "extern \"C\" int v12r2_answer() { return 42; }\n");
    write_file(root + "/src/lib.cpp", "int v12r2_lib_marker() { return 1; }\n");
    write_file(root + "/src/app.cpp",
               "extern \"C\" int v12r2_answer();\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", v12r2_answer()); return 0; }\n");
    write_file(root + "/include/v12r2lib.hpp",
               "#pragma once\ninline int v12r2_lib_inline() { return 7; }\n");
    write_file(root + "/data/one.txt", "one\n");
    write_file(root + "/data/two.txt", "two\n");
    return root;
}

// ---------------------------------------------------------------------------
// 1. UNINSTALL — the receipt is the contract; deletion is hash-verified
// ---------------------------------------------------------------------------

static void test_uninstall_removes_everything_it_owns() {
    const std::string root = make_project(k_r2_manifest);
    if (root.empty()) return;
    const std::string pfx = root + "/prefix";

    auto inst = run(g_vcpm + " install --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK(inst.code == 0);
    const fs::path receipt =
        fs::path(pfx) / "share" / "v12r2proj" / ".vcpm-receipt.json";
    CHECK(fs::exists(receipt));

    auto un = run(g_vcpm + " uninstall --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK_MSG(un.code == 0, "uninstall exits 0: " + un.out);
    CHECK(un.out.find("removed") != std::string::npos);

    // Every receipt-owned file is gone; the receipt is gone with them.
    nlohmann::json rj;
    try {
        rj = nlohmann::json::parse(read_bytes(receipt)); // must THROW: gone
        CHECK_MSG(false, "receipt removed by uninstall");
    } catch (const std::exception&) {
        CHECK(true);
    }
    CHECK(!fs::exists(fs::path(pfx) / "bin" / "myapp"));
    CHECK(!fs::exists(fs::path(pfx) / "lib" / "libsharedlib.so"));
    CHECK(!fs::exists(fs::path(pfx) / "lib" / "libmylib.a"));
    CHECK(!fs::exists(fs::path(pfx) / "include" / "mylib" / "v12r2lib.hpp"));
    CHECK(!fs::exists(fs::path(pfx) / "share" / "v12r2proj" / "data" / "one.txt"));

    // Bottom-up pruning: every dir we created is gone; the prefix ROOT
    // survives (it may host other projects' trees — we never touch it).
    CHECK(fs::exists(pfx));
    CHECK(!fs::exists(fs::path(pfx) / "bin"));
    CHECK(!fs::exists(fs::path(pfx) / "lib"));
    CHECK(!fs::exists(fs::path(pfx) / "include"));
    CHECK(!fs::exists(fs::path(pfx) / "share" / "v12r2proj"));
    CHECK(!fs::exists(fs::path(pfx) / "share"));
}

static void test_uninstall_keeps_tampered_files() {
    const std::string root = make_project(k_r2_manifest);
    if (root.empty()) return;
    const std::string pfx = root + "/prefix";
    auto inst = run(g_vcpm + " install --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK(inst.code == 0);

    // Tamper with one owned file: its hash no longer matches the receipt.
    // We delete only what we can PROVE is ours — the tampered file lives.
    write_file(pfx + "/bin/myapp", "not my app anymore\n");

    auto un = run(g_vcpm + " uninstall --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK_MSG(un.code != 0, "tampered uninstall exits nonzero: " + un.out);
    CHECK(un.out.find("kept") != std::string::npos);
    CHECK(un.out.find("myapp") != std::string::npos);
    // The tampered file survives with the user's bytes intact.
    CHECK(fs::exists(fs::path(pfx) / "bin" / "myapp"));
    CHECK_EQ(read_bytes(fs::path(pfx) / "bin" / "myapp"),
             std::string("not my app anymore\n"));
    // The receipt survives so the uninstall can be retried.
    CHECK(fs::exists(fs::path(pfx) / "share" / "v12r2proj" /
                     ".vcpm-receipt.json"));
    // Untouched owned files ARE removed (the law is per-file, not all-or-nothing).
    CHECK(!fs::exists(fs::path(pfx) / "lib" / "libsharedlib.so"));
    CHECK(!fs::exists(fs::path(pfx) / "share" / "v12r2proj" / "data" / "two.txt"));
}

static void test_uninstall_keeps_foreign_files() {
    const std::string root = make_project(k_r2_manifest);
    if (root.empty()) return;
    const std::string pfx = root + "/prefix";
    auto inst = run(g_vcpm + " install --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK(inst.code == 0);

    // A foreign file in bin/: not in the receipt → survives → bin/ is NOT
    // pruned (non-empty dirs are never removed).
    write_file(pfx + "/bin/foreign.txt", "mine, not yours\n");

    auto un = run(g_vcpm + " uninstall --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK_MSG(un.code == 0, "foreign-file uninstall exits 0: " + un.out);
    CHECK(fs::exists(fs::path(pfx) / "bin" / "foreign.txt"));
    CHECK(fs::exists(fs::path(pfx) / "bin")); // non-empty → not pruned
    // Everything else still goes: the receipt's own files are all gone, so
    // the receipt itself is removed and its dir pruned.
    CHECK(!fs::exists(fs::path(pfx) / "bin" / "myapp"));
    CHECK(!fs::exists(fs::path(pfx) / "share" / "v12r2proj"));
}

static void test_uninstall_without_receipt_is_honest_error() {
    const std::string root = make_project(k_r2_manifest);
    if (root.empty()) return;

    // No prefix at all: no flag, no env — the error names both escape hatches.
    unsetenv("VCPM_PREFIX");
    auto no_prefix = run(g_vcpm + " uninstall " + root + "/vcpm.json");
    CHECK_MSG(no_prefix.code != 0, "no-prefix uninstall exits nonzero");
    CHECK(no_prefix.out.find("--prefix") != std::string::npos);
    CHECK(no_prefix.out.find("VCPM_PREFIX") != std::string::npos);

    // Prefix given, but no receipt there: honest error, nonzero. A wrong
    // prefix must not fake a win.
    auto no_receipt =
        run(g_vcpm + " uninstall --prefix " + root + "/empty-prefix " +
            root + "/vcpm.json");
    CHECK_MSG(no_receipt.code != 0, "no-receipt uninstall exits nonzero");
    CHECK(no_receipt.out.find("receipt") != std::string::npos);

    // Unknown flag: the "unknown" law (same as install/compdb).
    auto bogus = run(g_vcpm + " uninstall --bogus " + root + "/vcpm.json");
    CHECK_MSG(bogus.code != 0, "unknown flag exits nonzero");
    CHECK(bogus.out.find("unknown") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 2. VCPM_PREFIX — env staging intent; flag beats env; empty = unset
// ---------------------------------------------------------------------------

static void test_vcpm_prefix_env_stages() {
    const std::string root = make_project(k_r2_manifest);
    if (root.empty()) return;
    const std::string pfx = root + "/envprefix";
    const std::string other = root + "/otherprefix";

    // Env var set, bare install (no flag): stages to the env dir.
    setenv("VCPM_PREFIX", pfx.c_str(), 1);
    auto inst = run(g_vcpm + " install " + root + "/vcpm.json");
    CHECK_MSG(inst.code == 0, "env-prefix install exits 0: " + inst.out);
    CHECK(fs::exists(fs::path(pfx) / "bin" / "myapp"));
    CHECK(fs::exists(fs::path(pfx) / "share" / "v12r2proj" /
                     ".vcpm-receipt.json"));

    // Flag beats env: --prefix wins — the flag's dir is born, the env's
    // dir (a fresh one, set just for this proof) is never born.
    const std::string envdir2 = root + "/envdir2";
    setenv("VCPM_PREFIX", envdir2.c_str(), 1);
    auto inst2 = run(g_vcpm + " install --prefix " + other + " " +
                     root + "/vcpm.json");
    CHECK(inst2.code == 0);
    CHECK(fs::exists(fs::path(other) / "bin" / "myapp"));
    CHECK(!fs::exists(envdir2));

    // Empty env = unset: bare install falls back to the deps-only contract
    // (the manifest HAS deps? no — this fixture has none, so the honest
    // "nothing to install" is the proof the env was ignored).
    setenv("VCPM_PREFIX", "", 1);
    auto inst3 = run(g_vcpm + " install " + root + "/vcpm.json");
    CHECK_MSG(inst3.code == 0, "empty-env install exits 0");
    CHECK(inst3.out.find("nothing to install") != std::string::npos);

    // Uninstall through the env var: bare `vcpm uninstall` with
    // VCPM_PREFIX set removes exactly what env-prefix install staged.
    setenv("VCPM_PREFIX", pfx.c_str(), 1);
    auto un = run(g_vcpm + " uninstall " + root + "/vcpm.json");
    CHECK_MSG(un.code == 0, "env-prefix uninstall exits 0: " + un.out);
    CHECK(!fs::exists(fs::path(pfx) / "bin" / "myapp"));
    CHECK(!fs::exists(fs::path(pfx) / "share" / "v12r2proj"));
    // The flag-precedence prefix is untouched (env uninstall doesn't touch it).
    CHECK(fs::exists(fs::path(other) / "bin" / "myapp"));

    unsetenv("VCPM_PREFIX");
}

static void test_vcpm_prefix_cannot_break_deps_only_contract() {
    // The asymmetry: a manifest WITHOUT an install block +
    // VCPM_PREFIX set keeps its deps-only contract — an env var can never
    // turn a successful bare install into an error. (--prefix on such a
    // manifest remains an honest error: that one IS explicit intent.)
    const std::string root = make_project(R"MANIFEST({
  "name": "nodepsproj",
  "std": "c++20",
  "targets": {
    "tiny": {"type": "app", "src": ["src/app.cpp"]}
  }
})MANIFEST");
    if (root.empty()) return;
    write_file(root + "/src/app.cpp", "int main() { return 0; }\n");

    setenv("VCPM_PREFIX", (root + "/never").c_str(), 1);
    auto inst = run(g_vcpm + " install " + root + "/vcpm.json");
    CHECK_MSG(inst.code == 0,
              "env-prefix cannot break deps-only contract: " + inst.out);
    CHECK(inst.out.find("nothing to install") != std::string::npos);
    CHECK(!fs::exists(root + "/never"));

    // The flag, on the other hand, is explicit intent — and intent is
    // answered honestly: no install block → honest error, no tree born.
    auto inst2 = run(g_vcpm + " install --prefix " + root + "/pfx " +
                     root + "/vcpm.json");
    CHECK_MSG(inst2.code != 0, "flag-prefix without install block errors");
    CHECK(inst2.out.find("install") != std::string::npos);
    CHECK(!fs::exists(root + "/pfx"));

    unsetenv("VCPM_PREFIX");
}

// ---------------------------------------------------------------------------
// 3. RPATH — $ORIGIN/../lib rides the staged app; the staged app runs
// ---------------------------------------------------------------------------

static void test_rpath_makes_staged_app_run() {
    const std::string root = make_project(k_r2_manifest);
    if (root.empty()) return;
    const std::string pfx = root + "/prefix";
    auto inst = run(g_vcpm + " install --prefix " + pfx + " " + root + "/vcpm.json");
    CHECK(inst.code == 0);

    // readelf -d: the staged app carries $ORIGIN/../lib (and $ORIGIN).
#if defined(__APPLE__)
    // The Mach-O evidence word: otool -l lists the rpath load commands —
    // @loader_path/../lib (the install layout) and @loader_path (the
    // build-tree home): the same meaning $ORIGIN carries on ELF.
    auto dyn = run("otool -l " + pfx + "/bin/myapp");
    CHECK_MSG(dyn.code == 0, "otool exits 0: " + dyn.out);
    CHECK(dyn.out.find("@loader_path/../lib") != std::string::npos);
    CHECK(dyn.out.find("@loader_path") != std::string::npos);
#else
    auto dyn = run("readelf -d " + pfx + "/bin/myapp");
    CHECK_MSG(dyn.code == 0, "readelf exits 0: " + dyn.out);
    CHECK(dyn.out.find("$ORIGIN/../lib") != std::string::npos);
    CHECK(dyn.out.find("$ORIGIN") != std::string::npos);
#endif

    // The ultimate proof: run the STAGED app with LD_LIBRARY_PATH stripped.
    // The symbol resolves through RPATH → <pfx>/lib/libsharedlib.so.
    auto staged_run = run("env -u LD_LIBRARY_PATH " + pfx + "/bin/myapp");
    CHECK_MSG(staged_run.code == 0,
              "staged app runs via RPATH: " + staged_run.out);
    CHECK(staged_run.out.find("42") != std::string::npos);
}

static void test_no_install_block_means_origin_only() {
    // The build-tree law is unchanged: no install block → $ORIGIN only
    // (the .so rides next to the app in .build/bin; no ../lib exists to
    // point at). Semantics in, flags out: the RPATH extension is earned
    // by the install block's declaration, never free.
    const std::string root = make_project(R"MANIFEST({
  "name": "noshipproj",
  "std": "c++20",
  "targets": {
    "sharedlib": {"type": "lib", "linkage": "shared", "src": ["src/sharedlib.cpp"]},
    "myapp": {"type": "app", "src": ["src/app.cpp"], "deps": ["sharedlib"]}
  }
})MANIFEST");
    if (root.empty()) return;

    auto build = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_MSG(build.code == 0, "build exits 0: " + build.out);
#if defined(__APPLE__)
    // The Mach-O evidence word: otool -l lists the rpath load commands —
    // @loader_path (the build-tree home); no install block, no ../lib.
    auto dyn = run("otool -l " + root + "/.build/bin/myapp");
    CHECK(dyn.out.find("@loader_path") != std::string::npos);
    CHECK_MSG(dyn.out.find("@loader_path/../lib") == std::string::npos,
              "no install block → no ../lib rpath: " + dyn.out);
#else
    auto dyn = run("readelf -d " + root + "/.build/bin/myapp");
    CHECK(dyn.out.find("$ORIGIN") != std::string::npos);
    CHECK_MSG(dyn.out.find("$ORIGIN/../lib") == std::string::npos,
              "no install block → no ../lib rpath: " + dyn.out);
#endif
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    unsetenv("VCPM_PREFIX"); // hermetic: the shell's env never leaks in
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_uninstall");

    test_uninstall_removes_everything_it_owns();
    test_uninstall_keeps_tampered_files();
    test_uninstall_keeps_foreign_files();
    test_uninstall_without_receipt_is_honest_error();
    test_vcpm_prefix_env_stages();
    test_vcpm_prefix_cannot_break_deps_only_contract();
    test_rpath_makes_staged_app_run();
    test_no_install_block_means_origin_only();

    return harness::summary("test_uninstall");
}