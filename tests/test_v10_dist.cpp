// tests/test_v10_dist.cpp — the V10-R1 contract: single-binary install.
//
// THE LAW (Commander's ruling, 2026-12-14): vcpm distributes as ONE binary
// on PATH — the npm `install -g` moment. The contract, in evidence:
//
//   1. `make install PREFIX=<dir>` lands EXECUTABLE vcpm AND
//      vcpm-plugin-glsl at <dir>/bin/ — the product pair, no more, no less.
//      A test binary must be runnable; the same honesty applies to a
//      distributed binary: it must RUN, not merely exist.
//   2. POSITION INDEPENDENCE — the installed binary works from ANY cwd:
//      it probes the toolchain through PATH (nothing embedded), generates
//      .build/ relative to the PROJECT root (not the binary's home), and
//      needs no trace of the source tree it was built from. A fixture is
//      built end-to-end from a cwd that never sees the repo.
//   3. IDEMPOTENCE — install twice, both exit 0, the binary still works.
//      (The sacred clean law extends: install may only ever touch
//      $(PREFIX)/bin/vcpm* — never the source tree, never .git.)
//   4. `make uninstall PREFIX=<dir>` removes exactly what install placed.
//   5. THE VERSION STAMP — `vcpm --version` exits 0 and names the product
//      and a semver token. A distributed binary that cannot say WHO IT IS
//      is a mystery; npm's first command after install is `--version`.
//
// Magic numbers are evidence: every literal below is a claim the
// implementation must honor.

#include "harness.hpp"

#include <sys/wait.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (same house style as the other suites)
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                  // per-run fixture dir
static std::string g_root;                  // repo root (empty => skip)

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

static bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v10-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// Locate the repo root: walk up from the CLI binary's directory looking for
// the Makefile AND src/vcpm/main.cpp together. No root (an installed binary
// run from /usr, say) -> skip honestly, no phantom checks. Same discovery
// law as test_v9_selfhost, extended with the Makefile witness.
static void find_root() {
    std::error_code ec;
    for (fs::path p = fs::path(g_vcpm).parent_path(); !p.empty();
         p = p.parent_path()) {
        if (fs::exists(p / "Makefile", ec) &&
            fs::exists(p / "src/vcpm/main.cpp", ec)) {
            g_root = p.string();
            return;
        }
    }
    for (fs::path p = fs::current_path(ec); !p.empty(); p = p.parent_path()) {
        if (fs::exists(p / "Makefile", ec) &&
            fs::exists(p / "src/vcpm/main.cpp", ec)) {
            g_root = p.string();
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// 1. install lands the product pair, executable
// ---------------------------------------------------------------------------

static void test_install_lands_product_pair() {
    if (g_root.empty()) return; // honest skip, no phantom checks
    std::string prefix = g_tmp + "/prefix1";
    auto r = run("make -C " + g_root + " install PREFIX=" + prefix);
    CHECK_MSG(r.code == 0, "make install must exit 0: " + r.out);
    CHECK_MSG(file_exists(prefix + "/bin/vcpm"),
              "install must land bin/vcpm");
    CHECK_MSG(file_exists(prefix + "/bin/vcpm-plugin-glsl"),
              "install must land bin/vcpm-plugin-glsl — the product pair "
              "rides together (bare plugin entries resolve through PATH)");
    // The installed binary must RUN, not merely exist (the sidecar lesson:
    // a test binary must be executable; a distributed binary must be too).
    auto h = run(prefix + "/bin/vcpm --help");
    CHECK_MSG(h.code == 0, "the installed vcpm must be executable: " + h.out);
    CHECK_MSG(h.out.find("usage:") != std::string::npos,
              "the installed vcpm must answer --help with usage");
    // Nothing ELSE may land: install places the product pair, no more.
    int extra = 0;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(prefix + "/bin", ec)) {
        std::string name = e.path().filename().string();
        if (name != "vcpm" && name != "vcpm-plugin-glsl") ++extra;
    }
    CHECK_EQ(extra, 0);
}

// ---------------------------------------------------------------------------
// 2. position independence: the installed binary builds a fixture from a cwd
//    that never sees the source tree
// ---------------------------------------------------------------------------

static void test_installed_binary_is_position_independent() {
    if (g_root.empty()) return;
    std::string prefix = g_tmp + "/prefix2";
    auto i = run("make -C " + g_root + " install PREFIX=" + prefix);
    CHECK_MSG(i.code == 0, "install must succeed: " + i.out);

    // A fixture in a foreign cwd: the installed binary must generate, build,
    // and the resulting app must run — with no trace of the repo involved.
    std::string work = g_tmp + "/foreign-cwd";
    write_file(work + "/vcpm.json",
               R"JSON({"name": "dist-fixture", "std": "c++20",
                       "targets": {"hello": {"type": "app",
                                              "src": ["hello.cpp"]}}})JSON");
    write_file(work + "/hello.cpp",
               "#include <cstdio>\n"
               "int main() { std::puts(\"hello from the installed binary\");"
               " return 0; }\n");
    auto b = run("cd " + work + " && " + prefix + "/bin/vcpm build");
    CHECK_MSG(b.code == 0, "the installed binary must build from a foreign "
                            "cwd: " + b.out);
    auto d = run(work + "/.build/bin/hello");
    CHECK_MSG(d.code == 0 &&
                  d.out.find("hello from the installed binary") !=
                      std::string::npos,
              "the fixture built by the installed binary must run: " + d.out);
}

// ---------------------------------------------------------------------------
// 3. idempotence: install twice, both exit 0, binary still works
// ---------------------------------------------------------------------------

static void test_install_is_idempotent() {
    if (g_root.empty()) return;
    std::string prefix = g_tmp + "/prefix3";
    auto r1 = run("make -C " + g_root + " install PREFIX=" + prefix);
    CHECK_MSG(r1.code == 0, "first install must exit 0: " + r1.out);
    auto r2 = run("make -C " + g_root + " install PREFIX=" + prefix);
    CHECK_MSG(r2.code == 0, "reinstall must exit 0 (idempotence): " + r2.out);
    auto h = run(prefix + "/bin/vcpm --help");
    CHECK_MSG(h.code == 0, "the binary must still work after reinstall: " +
                                h.out);
}

// ---------------------------------------------------------------------------
// 4. uninstall removes exactly what install placed
// ---------------------------------------------------------------------------

static void test_uninstall_removes_product_pair() {
    if (g_root.empty()) return;
    std::string prefix = g_tmp + "/prefix4";
    auto i = run("make -C " + g_root + " install PREFIX=" + prefix);
    CHECK_MSG(i.code == 0, "install must succeed: " + i.out);
    auto u = run("make -C " + g_root + " uninstall PREFIX=" + prefix);
    CHECK_MSG(u.code == 0, "make uninstall must exit 0: " + u.out);
    CHECK_MSG(!file_exists(prefix + "/bin/vcpm"),
              "uninstall must remove bin/vcpm");
    CHECK_MSG(!file_exists(prefix + "/bin/vcpm-plugin-glsl"),
              "uninstall must remove bin/vcpm-plugin-glsl");
    // The sacred law: uninstall touches ONLY what install placed. The source
    // tree must survive — it is the evidence, not the artifact.
    CHECK_MSG(file_exists(g_root + "/src/vcpm/main.cpp"),
              "uninstall must never touch the source tree");
    // Uninstall is idempotent: removing twice exits 0 (rm -f semantics).
    auto u2 = run("make -C " + g_root + " uninstall PREFIX=" + prefix);
    CHECK_MSG(u2.code == 0, "re-uninstall must exit 0: " + u2.out);
}

// ---------------------------------------------------------------------------
// 5. the version stamp: `vcpm --version` names the product and a semver
// ---------------------------------------------------------------------------

static bool looks_like_semver(const std::string& s) {
    // X.Y.Z with digits — the npm lineage demands a version anyone can read.
    int dots = 0;
    bool saw_digit = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') saw_digit = true;
        if (c == '.') ++dots;
    }
    return saw_digit && dots >= 2;
}

static void test_version_stamp() {
    if (g_root.empty()) return;
    // Both the bootstrap build and the installed pair must carry the stamp.
    auto b = run(g_vcpm + " --version");
    CHECK_MSG(b.code == 0, "vcpm --version must exit 0: " + b.out);
    CHECK_MSG(b.out.find("vcpm") != std::string::npos,
              "the version stamp must name the product: " + b.out);
    CHECK_MSG(looks_like_semver(b.out),
              "the version stamp must carry a semver token: " + b.out);
    auto prefix = g_tmp + "/prefix5";
    auto i = run("make -C " + g_root + " install PREFIX=" + prefix);
    CHECK_MSG(i.code == 0, "install must succeed: " + i.out);
    auto v = run(prefix + "/bin/vcpm --version");
    CHECK_MSG(v.code == 0 && v.out.find("vcpm") != std::string::npos &&
                  looks_like_semver(v.out),
              "the INSTALLED binary must carry the version stamp: " + v.out);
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
    if (g_tmp.empty()) return harness::summary("test_v10_dist");
    find_root();

    test_install_lands_product_pair();
    test_installed_binary_is_position_independent();
    test_install_is_idempotent();
    test_uninstall_removes_product_pair();
    test_version_stamp();

    return harness::summary("test_v10_dist");
}