// tests/test_v13_git_deps.cpp — V13-R2: git deps, lock-pinned commits
//
// The laws pinned here, each a claim the implementation must honor:
//   1. GIT DEPS RESOLVE — a deps value {"git": url, "tag"|"rev": pin} names
//      a Git package. `vcpm install` clones/fetches it into
//      .dependencies/vcpm/<name>/ (the node_modules of the git channel),
//      checks out the pinned commit, and the SAME model-level lowering runs
//      on the cached manifest: lib targets lower, public includes ride every
//      compiled edge, archives ride every link edge. Local git fixtures via
//      file:// URLs need no network — git is the transport.
//   2. THE LOCK IS THE LAW — the resolved commit is pinned in vcpm.lock as
//      {"url": ..., "rev": <full sha>}, born from evidence (git rev-parse
//      HEAD), written only after success. The intent hierarchy:
//        a. a manifest "rev" pin WINS over the lock (explicit commit intent);
//        b. otherwise the lock's commit WINS — tags move, the lock does not
//           (reproducibility across time; npm's own law);
//        c. otherwise the manifest's tag pin resolves locally, or HEAD when
//           unpinned — first resolution locks it.
//      A lock entry whose url contradicts the manifest dies, naming both.
//   3. HONEST DEATH — a dead rev dies naming the pin; a dead url dies with
//      git's own words; a cached checkout that is not a git repository dies
//      naming the path. No phantom locks: a failed install writes none.
//   4. THE CACHE IS TRUTH — when no pin asks for more, the local checkout is
//      the resolution (offline reinstall works with the remote DELETED).
//      Deleting the checkout re-resolves from the remote.
//   5. ONE NAMESPACE — a git dep's lib colliding with a root target dies
//      "claimed", exactly like the path-dep law (test_v13_path_deps).
//   6. THE RESOLUTION BOUNDARY — registry-kind deps RESOLVE (V13-R3): a
//      vcpm-git registry composes base + "/" + package into the wire url and
//      the dep is rewritten IN PLACE to git kind, so laws 1–5 apply
//      unchanged; the lock's evidence key is the MANIFEST key, never the
//      package name. The lock's git shape is closed.
//
// Magic numbers are evidence: every literal below is a claim.

#include "vcpm/lockfile.hpp"

#include "harness.hpp"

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
static std::string g_git = "git";          // resolved git binary (argv-independent)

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

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' ||
                     s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                     s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

// Run git against a directory; combined output. Identity flags keep the
// fixture commits hermetic (no ~/.gitconfig dependence).
static std::string gitx(const std::string& dir, const std::string& args) {
    const std::string cmd = "git -c user.name=vcpm-test -c user.email=test@vcpm.invalid -C '" +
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

static std::string read_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string replace_all(std::string s, const std::string& from,
                               const std::string& to) {
    for (size_t pos = 0; (pos = s.find(from, pos)) != std::string::npos;) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v13git-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    for (size_t i = 0; i < sizeof(tmpl) - 1; ++i) buf[i] = tmpl[i];
    buf[sizeof(tmpl) - 1] = '\0';
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// ---------------------------------------------------------------------------
// The fixture. Layout under one tmp root:
//   remote/ — the "upstream" git package: lib gitdep_math (public header),
//             ghost-source app gitdep_app (proof only-lib-lowers survives
//             the git channel too), committed at sha S1.
//   root/   — the consumer: app main_app, deps injected by the test.
//
// The root deps JSON template understands two placeholders:
//   @GIT_URL@ -> file://<remote>   (the local transport; no network)
//   @SHA1@    -> S1                (the initial commit)
// ---------------------------------------------------------------------------

struct fixture {
    std::string tmp;
    std::string root, remote;
    std::string root_manifest;
    std::string s1; // initial commit sha (40-hex)
};

static fixture make_fixture(const std::string& root_deps_json) {
    fixture f;
    f.tmp = make_tmpdir();
    if (f.tmp.empty()) return f;
    f.root = f.tmp + "/root";
    f.remote = f.tmp + "/remote";
    f.root_manifest = f.root + "/vcpm.json";

    write_file(f.remote + "/vcpm.json", R"({
  "name": "gitdep-pkg",
  "std": "c++20",
  "targets": {
    "gitdep_math": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "gitdep_app": {"type": "app", "src": ["ghost/nothing/*.cpp"]}
  }
})");
    write_file(f.remote + "/src/math.cpp",
               "extern \"C\" int gitdep_math_add(int a, int b) { return a + b; }\n");
    write_file(f.remote + "/include/gitdep/math.hpp",
               "#pragma once\nextern \"C\" int gitdep_math_add(int a, int b);\n");
    gitx(f.remote, "init -q");
    gitx(f.remote, "add -A");
    gitx(f.remote, "commit -q -m s1");
    f.s1 = git_sha(f.remote);

    write_file(f.root_manifest,
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": )") +
                   replace_all(replace_all(root_deps_json, "@GIT_URL@",
                                          "file://" + f.remote),
                              "@SHA1@", f.s1) +
                   "\n}");
    write_file(f.root + "/src/main.cpp",
               "#include <gitdep/math.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", gitdep_math_add(2, 3));"
               " return 0; }\n");
    return f;
}

// Advance the remote by one commit (math becomes a+b+100); return the sha.
static std::string bump_remote(const fixture& f) {
    write_file(f.remote + "/src/math.cpp",
               "extern \"C\" int gitdep_math_add(int a, int b) { return a + b + 100; }\n");
    gitx(f.remote, "add -A");
    gitx(f.remote, "commit -q -m bump");
    return git_sha(f.remote);
}

// The lock's git-channel evidence for a dep, parsed back through the product's
// own total parser. Returns {url, rev}; "" when absent.
static std::pair<std::string, std::string> lock_git_entry(const fixture& f,
                                                          const std::string& name) {
    const auto lr = vcpm::lockfile::parse(read_bytes(fs::path(f.root) / "vcpm.lock"));
    if (!lr.ok) return {"", ""};
    auto it = lr.value.git.find(name);
    if (it == lr.value.git.end()) return {"", ""};
    return {it->second.url, it->second.rev};
}

// ---------------------------------------------------------------------------
// 1. resolution — clone, checkout, build, run
// ---------------------------------------------------------------------------

static void test_git_rev_pin_resolves_and_builds() {
    const fixture f =
        make_fixture(R"({"gitdep": {"git": "@GIT_URL@", "rev": "@SHA1@"}})");
    if (f.tmp.empty()) return;

    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "git-dep install exits 0: " + i.out);

    // The checkout landed in the git channel's node_modules:
    CHECK(fs::exists(fs::path(f.root) / ".dependencies" / "vcpm" / "gitdep" /
                     "vcpm.json"));
    CHECK_EQ(trim(gitx((fs::path(f.root) / ".dependencies" / "vcpm" / "gitdep").string(),
                       "rev-parse HEAD")),
             f.s1);

    // The lock records url+rev — the product's own parser reads it back:
    const auto entry = lock_git_entry(f, "gitdep");
    CHECK_EQ(entry.first, "file://" + f.remote);
    CHECK_EQ(entry.second, f.s1);

    // The build consumes it exactly like a path dep: lib lowers, app links,
    // the binary runs. Only lib targets lower (the ghost app is absent).
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "git-dep build exits 0: " + b.out);
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "git-dep app runs: " + r.out);
    CHECK_EQ(trim(r.out), std::string("5"));
    CHECK(!fs::exists(fs::path(f.root) / ".build" / "bin" / "gitdep_app"));
    CHECK(fs::exists(fs::path(f.root) / ".build" / "bin" / "libgitdep_math.a"));

    // The graph speaks .dependencies coordinates:
    const std::string ninja =
        read_bytes(fs::path(f.root) / ".build" / "build.ninja");
    CHECK(ninja.find(".dependencies/vcpm/gitdep/src/math.cpp") !=
          std::string::npos);
    CHECK(ninja.find("-I.dependencies/vcpm/gitdep/include") !=
          std::string::npos);
}

static void test_git_tag_pin_resolves_to_sha() {
    const fixture f =
        make_fixture(R"({"gitdep": {"git": "@GIT_URL@", "tag": "v1.0.0"}})");
    if (f.tmp.empty()) return;
    gitx(f.remote, "tag v1.0.0");

    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "tag-pinned install exits 0: " + i.out);
    // The tag resolved to the commit it points at — evidence, verbatim:
    const auto entry = lock_git_entry(f, "gitdep");
    CHECK_EQ(entry.second, f.s1);

    // LAW 2b: tags move, the lock does not. Bump the remote AND move the tag;
    // the lock still pins S1, and the build still compiles S1's math.
    const std::string s2 = bump_remote(f);
    CHECK(s2 != f.s1);
    gitx(f.remote, "tag -f v1.0.0");
    auto i2 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i2.code == 0, "reinstall exits 0: " + i2.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, f.s1);
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "rebuild exits 0: " + b.out);
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_EQ(trim(r.out), std::string("5")); // NOT 105: the lock held.
}

static void test_rev_pin_overrides_lock() {
    // LAW 2a: a manifest rev pin is the strongest intent — it overrides the
    // lock. Install at S1, then pin the manifest at S2: the checkout follows.
    const fixture f =
        make_fixture(R"({"gitdep": {"git": "@GIT_URL@", "rev": "@SHA1@"}})");
    if (f.tmp.empty()) return;
    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "first install exits 0: " + i.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, f.s1);

    const std::string s2 = bump_remote(f);
    write_file(f.root_manifest,
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": {"gitdep": {"git": "file://)") +
               f.remote + std::string(R"(", "rev": )") + "\"" + s2 + "\"" +
               std::string(R"(}}
})"));
    auto i2 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i2.code == 0, "rev-pinned reinstall exits 0: " + i2.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, s2);
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "rebuild exits 0: " + b.out);
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_EQ(trim(r.out), std::string("105")); // S2's math: the pin won.
}

static void test_unpinned_truth_table() {
    // LAW 2c: unpinned = HEAD at first resolution, locked thereafter.
    const fixture f = make_fixture(R"({"gitdep": {"git": "@GIT_URL@"}})");
    if (f.tmp.empty()) return;
    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "unpinned install exits 0: " + i.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, f.s1);

    // The lock holds across a moved HEAD (law 2b).
    bump_remote(f);
    auto i2 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i2.code == 0, "reinstall exits 0: " + i2.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, f.s1);

    // Delete the lock: the CACHE is the truth (law 4) — local HEAD (S1) is
    // recorded again, not the remote's new one. No fetch without a pin
    // asking for more.
    std::error_code ec;
    fs::remove(fs::path(f.root) / "vcpm.lock", ec);
    auto i3 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i3.code == 0, "lock-deleted install exits 0: " + i3.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, f.s1);

    // Delete the checkout AND the lock: with neither cache nor history, a
    // fresh clone re-resolves from the remote (law 4) — nothing remembers S1.
    // (The lock's authority never depended on the cache's presence: law 2b
    // holds with or without one; this step removes BOTH to show law 4.)
    fs::remove_all(fs::path(f.root) / ".dependencies" / "vcpm" / "gitdep", ec);
    fs::remove(fs::path(f.root) / "vcpm.lock", ec);
    auto i4 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i4.code == 0, "cache-deleted install exits 0: " + i4.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, git_sha(f.remote));
}

// ---------------------------------------------------------------------------
// 2. honest death & the cache-is-truth law
// ---------------------------------------------------------------------------

static void test_offline_against_cache() {
    // Install once; then DESTROY the remote. Reinstall must still succeed:
    // the cached checkout satisfies the lock's pin without the network.
    const fixture f =
        make_fixture(R"({"gitdep": {"git": "@GIT_URL@", "rev": "@SHA1@"}})");
    if (f.tmp.empty()) return;
    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "first install exits 0: " + i.out);

    std::error_code ec;
    fs::remove_all(f.remote, ec);
    auto i2 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i2.code == 0, "offline reinstall exits 0: " + i2.out);
    CHECK_EQ(lock_git_entry(f, "gitdep").second, f.s1);

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "offline build exits 0: " + b.out);
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_EQ(trim(r.out), std::string("5"));
}

static void test_dead_rev_dies_honestly() {
    // A rev that exists in no ref: honest death, naming the pin — at build
    // AND install — and NO phantom lock.
    const std::string dead(40, '0');
    const fixture f = make_fixture("{}");
    if (f.tmp.empty()) return;
    write_file(
        f.root_manifest,
        std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": {"gitdep": {"git": "file://)") +
        f.remote + std::string(R"(", "rev": ")") + dead + std::string(R"("}}
})"));
    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code != 0, "dead rev dies at install");
    CHECK(i.out.find(dead) != std::string::npos);
    CHECK_MSG(!fs::exists(fs::path(f.root) / "vcpm.lock"),
              "failed install writes no phantom lock");
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "dead rev dies at build");
    CHECK(b.out.find(dead) != std::string::npos);
}

static void test_url_mismatch_dies() {
    // The lock pins one url, the manifest declares another: dead, naming both.
    const fixture f =
        make_fixture(R"({"gitdep": {"git": "@GIT_URL@", "rev": "@SHA1@"}})");
    if (f.tmp.empty()) return;
    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "first install exits 0: " + i.out);
    write_file(f.root + "/vcpm.lock",
               std::string(R"JSON({"lockfileVersion": 1, "dependencies": {"gitdep": {"url": "file:///nonexistent-vcpm-gitlock/x.git", "rev": ")JSON") +
                   f.s1 + R"JSON("}}})JSON");
    auto i2 = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i2.code != 0, "url mismatch dies");
    CHECK(i2.out.find("nonexistent-vcpm-gitlock") != std::string::npos);
    CHECK(i2.out.find(f.remote) != std::string::npos);
}

static void test_collision_dies() {
    // ONE NAMESPACE extends to the git channel: a git dep's lib colliding
    // with a root target dies "claimed", exactly like the path-dep law.
    const fixture f = make_fixture(R"({"gitdep": {"git": "@GIT_URL@"}})");
    if (f.tmp.empty()) return;
    write_file(f.root_manifest,
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]},
    "gitdep_math": {"type": "lib", "src": ["src/main.cpp"]}
  },
  "deps": {"gitdep": {"git": "file://)") + f.remote + std::string(R"("}}
})"));
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "git-dep lib collision dies");
    CHECK(b.out.find("gitdep_math") != std::string::npos);
    CHECK(b.out.find("claimed") != std::string::npos);
}

static void test_validate_stays_pure_git() {
    // validate() is the schema contract, not the filesystem: a git dep
    // pointing into the void validates fine (the clone is a BUILD-time fact).
    const fixture f = make_fixture("{}");
    if (f.tmp.empty()) return;
    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "deps": {"gitdep": {"git": "file:///nonexistent-vcpm-validate.git"}}
})");
    auto v = run(g_vcpm + " validate " + f.root_manifest);
    CHECK_MSG(v.code == 0, "validate stays pure: " + v.out);
}

// ---------------------------------------------------------------------------
// 3. channel boundaries
// ---------------------------------------------------------------------------

static void test_git_only_install_never_touches_vcpkg() {
    // Hermetic PATH: git present, vcpkg absent. A git-only project installs
    // without ever consulting vcpkg — the V13-R1 channel-separation law,
    // extended to the git channel.
    const fixture f = make_fixture(R"({"gitdep": {"git": "@GIT_URL@"}})");
    if (f.tmp.empty()) return;
    const std::string hermetic_bin = f.tmp + "/hermetic-bin";
    fs::create_directories(hermetic_bin);
    std::error_code ec;
    // The hermetic PATH holds ONLY git (+ sh for popen): if install
    // consulted vcpkg or pkg-config, it would die looking for them.
    fs::create_symlink(g_git, hermetic_bin + "/git", ec);
    fs::create_symlink("/bin/sh", hermetic_bin + "/sh", ec);
    const char* old_path = std::getenv("PATH");
    const std::string saved = old_path ? old_path : "";
    setenv("PATH", hermetic_bin.c_str(), 1);
    auto i = run(g_vcpm + " install " + f.root_manifest);
    if (old_path)
        setenv("PATH", saved.c_str(), 1);
    else
        unsetenv("PATH");
    CHECK_MSG(i.code == 0, "hermetic git-only install exits 0: " + i.out);
    CHECK(i.out.find("1 git dependency") != std::string::npos);
    CHECK(fs::exists(fs::path(f.root) / "vcpm.lock"));
    // The proof vcpkg was never consulted: its territory stays empty.
    CHECK(!fs::exists(fs::path(f.root) / ".dependencies" / "vcpkg_installed"));
}

static void test_registry_kind_resolves_via_composed_url() {
    // V13-R3 rewrote the old refusal law: a vcpm-git-kind registry dep is
    // forwarded, NOT refused. The wire url composes base + "/" + package
    // name (trailing slashes stripped); the dep is rewritten IN PLACE to git
    // kind, so laws 1–5 apply unchanged. The lock's evidence key is the
    // MANIFEST key ("mylib") — deliberately NOT the package name ("p"), so
    // the key law is pinned independently of a naming coincidence.
    const fixture f = make_fixture("{}");
    if (f.tmp.empty()) return;

    // The registry base: a directory of package sub-repos. Only "p" exists;
    // the composed url must name it exactly.
    const std::string base = f.tmp + "/regbase";
    const std::string pkg = base + "/p";
    write_file(pkg + "/vcpm.json", R"({
  "name": "regp",
  "std": "c++20",
  "targets": {
    "regp_math": {"type": "lib", "src": ["src/*.cpp"], "publicIncludeDirs": ["include"]}
  }
})");
    write_file(pkg + "/src/math.cpp",
               "extern \"C\" int regp_math_add(int a, int b) { return a + b + 7; }\n");
    write_file(pkg + "/include/regp/math.hpp",
               "#pragma once\nextern \"C\" int regp_math_add(int a, int b);\n");
    gitx(pkg, "init -q");
    gitx(pkg, "add -A");
    gitx(pkg, "commit -q -m s1");
    const std::string sha = git_sha(pkg);

    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "registries": {
    "corp": {"kind": "vcpm-git", "url": "file://@BASE@"}
  },
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": {"mylib": {"registry": "corp", "package": "p", "rev": "@SHA@"}}
})");
    auto r = read_bytes(fs::path(f.root_manifest));
    write_file(f.root_manifest,
               replace_all(replace_all(r, "@BASE@", base), "@SHA@", sha));
    // The fixture's root main.cpp includes gitdep's header; point it at the
    // forwarded package's header instead.
    write_file(f.root + "/src/main.cpp",
               "#include <regp/math.hpp>\n#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", regp_math_add(2, 3)); return 0; }\n");

    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code == 0, "registry dep install exits 0: " + i.out);
    // The lock's git-channel evidence: MANIFEST key, composed url, full sha.
    const auto e = lock_git_entry(f, "mylib");
    CHECK_EQ(e.first, "file://" + base + "/p");
    CHECK_EQ(e.second, sha);
    // And the forwarded lib lowers: the app builds and runs.
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "registry-forwarded build exits 0: " + b.out);
    auto rr = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(rr.code == 0, "the forwarded app must run: " + rr.out);
    CHECK_EQ(trim(rr.out), std::string("12"));
}

static void test_git_dep_vcpkg_channel_flows_through_guard() {
    // The git dep declares a vcpkg-channel dep of its own. The root build
    // must flow it through the V3 resolution guard: pre-install, that guard
    // says "nothing is installed; run `vcpm install` first" — the same law
    // the path-dep channel flows.
    const fixture f = make_fixture(R"({"gitdep": {"git": "@GIT_URL@"}})");
    if (f.tmp.empty()) return;
    write_file(f.remote + "/vcpm.json", R"({
  "name": "gitdep-pkg",
  "std": "c++20",
  "targets": {
    "gitdep_math": {"type": "lib", "src": ["src/*.cpp"]}
  },
  "deps": {"fakelib": "*"}
})");
    gitx(f.remote, "add -A");
    gitx(f.remote, "commit -q -m vcpkg-channel-dep");
    // NOTE: the new commit moves HEAD; the manifest is unpinned, but the
    // LOCK does not exist yet, so the cache law records local HEAD. The
    // build must die at the V3 guard BEFORE any of that matters: pre-install,
    // the guard is the honest answer.
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "pre-install build dies at the guard");
    CHECK(b.out.find("nothing is installed") != std::string::npos);
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    {
        auto r = run("command -v git");
        if (r.code == 0) g_git = trim(r.out);
    }
    unsetenv("VCPM_PREFIX"); // hermetic: the shell's env never leaks in

    test_git_rev_pin_resolves_and_builds();
    test_git_tag_pin_resolves_to_sha();
    test_rev_pin_overrides_lock();
    test_unpinned_truth_table();
    test_offline_against_cache();
    test_dead_rev_dies_honestly();
    test_url_mismatch_dies();
    test_collision_dies();
    test_validate_stays_pure_git();
    test_git_only_install_never_touches_vcpkg();
    test_registry_kind_resolves_via_composed_url();
    test_git_dep_vcpkg_channel_flows_through_guard();

    return harness::summary("test_v13_git_deps");
}