// tests/test_v9_selfhost.cpp — the V9 contract: scripts polish (R1), then
// self-hosting (R2).
//
// The laws pinned here (MILESTONES.md V9, AGENTS.md invariants):
//
//   1. CUSTOM SCRIPT VERB — `vcpm run <name>` runs ANY script declared in the
//      manifest's "scripts" object (npm's `npm run <script>` lineage), and it
//      BUILDS FIRST (every script verb builds: the build is the cheap,
//      incremental part). Built-in verbs (build/test/run/install/validate/
//      doctor) always win over a same-named script; `vcpm run <name>` is the
//      universal escape hatch that reaches every declared script, even one
//      named "build".
//   2. THE DISAMBIGUATION LAW (shared with `vcpm test`): a file argument is
//      the manifest path; a non-file argument is a script name. Same rule,
//      same verb family — no third spelling.
//   3. EXIT-CODE PROPAGATION — a script's exit code IS vcpm's exit code
//      (42 out -> 42 back); a script killed by a signal exits 1 (no phantom
//      success). Tests never lie about failure, and neither does the CLI.
//   4. ENV SUBSTITUTION — script strings substitute {deps_inc} and
//      {deps_lib} with the RESOLVED dep flags (pkg-config --cflags/--libs,
//      the V3 law: flags from pkg-config, never filename archaeology). Order
//      is dep-NAME sorted (the manifest model is a std::map — determinism is
//      a law, not insertion order). No deps -> the tokens substitute to the
//      empty string (they vanish, they do not linger). Unknown {tokens} pass
//      through untouched: vcpm substitutes exactly two tokens, no magic.
//   5. ONE LAW, EVERY ENTRY — substitution applies to every script invocation
//      (`vcpm run`, `vcpm run <name>`, `vcpm test`), not just one.
//   6. DEFINES (V9-R2) — top-level "defines" is an array of strings riding
//      every app/lib/test compile edge as -D<entry>; NEVER a custom target.
//      The dogfood evidence: json.hpp #errors without
//      JSON_DIAGNOSTIC_POSITIONS=1 — the repo-root vcpm.json carries it.
//   7. SELF-HOSTING (V9-R2) — `vcpm build` at the repo root lands
//      .build/bin/vcpm, and the self-built CLI passes the contract suite.
//
// Magic numbers are evidence: every literal below is a claim the implementation
// must honor.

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

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

static bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

static size_t count_occurrences(const std::string& haystack,
                                const std::string& needle) {
    size_t count = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v9-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// A fixture root with a vcpm.json (and, for the build-first pins, a trivial
// app target's source).
static std::string make_root(const std::string& name,
                             const std::string& manifest) {
    const std::string root = g_tmp + "/" + name;
    fs::create_directories(root);
    write_file(root + "/vcpm.json", manifest);
    write_file(root + "/hello.cpp", "int main() { return 0; }\n");
    return root;
}

// ---------------------------------------------------------------------------
// 1. custom script verbs + exit-code propagation (V9-R1)
// ---------------------------------------------------------------------------

// One manifest, every script shape the law claims: start/test (built-in
// verbs), lint (a batch verb), fail42/boom/killme (exit-code shapes), and
// "build" (the shadowing claim: a same-named script never overrides a
// built-in verb, but `vcpm run build` reaches it).
static const char* k_verb_manifest = R"JSON({
  "name": "verbs",
  "targets": {
    "hello": { "type": "app", "src": ["hello.cpp"] }
  },
  "scripts": {
    "start": "echo start-script",
    "test": "exit 42",
    "lint": "echo linted",
    "fail42": "echo doomed; exit 42",
    "boom": "false",
    "killme": "kill -TERM $$",
    "build": "echo SHADOWED-BUILD-SCRIPT"
  }
})JSON";

static void test_custom_script_verbs() {
    const std::string root = make_root("verbs", k_verb_manifest);
    const std::string cd = "cd " + root + " && ";

    // `vcpm run <name>` runs the named script...
    auto lint = run(cd + g_vcpm + " run lint");
    CHECK_MSG(lint.code == 0, "vcpm run lint exits zero: " + lint.out);
    CHECK_MSG(lint.out.find("linted") != std::string::npos,
              "the named script's output reaches the user: " + lint.out);
    // ...and BUILDS FIRST (the build is the cheap, incremental part; every
    // script verb builds).
    CHECK_MSG(file_exists(root + "/.build/bin/hello"),
              "a script verb built the manifest's app target first");

    // `vcpm run` (no name) is the start script — the existing contract,
    // preserved; `vcpm run start` reaches the same script by name.
    auto start = run(cd + g_vcpm + " run");
    CHECK_MSG(start.code == 0 && start.out.find("start-script") != std::string::npos,
              "vcpm run still runs the start script: " + start.out);
    auto byname = run(cd + g_vcpm + " run start");
    CHECK_MSG(byname.code == 0 &&
                  byname.out.find("start-script") != std::string::npos,
              "vcpm run start names the same script: " + byname.out);

    // A file argument is still the manifest path (the disambiguation law
    // shared with `vcpm test`): a second manifest, its own start script.
    write_file(root + "/other.json",
               R"JSON({"name": "other", "scripts": {"start": "echo other-start"}})JSON");
    auto filearg = run(cd + g_vcpm + " run other.json");
    CHECK_MSG(filearg.code == 0 &&
                  filearg.out.find("other-start") != std::string::npos,
              "a file argument is the manifest path, as always: " + filearg.out);

    // An undeclared script name dies honestly, naming it.
    auto nosuch = run(cd + g_vcpm + " run nosuch");
    CHECK_MSG(nosuch.code != 0, "an undeclared script name exits nonzero");
    CHECK_MSG(nosuch.out.find("nosuch") != std::string::npos,
              "the diagnostic names the missing script: " + nosuch.out);

    // Built-in verbs win over same-named scripts...
    auto builtin = run(cd + g_vcpm + " build");
    CHECK_MSG(builtin.code == 0 &&
                  builtin.out.find("SHADOWED-BUILD-SCRIPT") == std::string::npos,
              "a script named \"build\" never shadows the built-in verb: " +
                  builtin.out);
    // ...but `vcpm run <name>` is the universal escape hatch: it reaches
    // every declared script, even one named "build".
    auto shadow = run(cd + g_vcpm + " run build");
    CHECK_MSG(shadow.code == 0 &&
                  shadow.out.find("SHADOWED-BUILD-SCRIPT") != std::string::npos,
              "vcpm run build reaches the script the verb shadows: " +
                  shadow.out);

    // --- exit-code propagation: a script's code IS vcpm's code ---------------
    auto f42 = run(cd + g_vcpm + " run fail42");
    CHECK_MSG(f42.code == 42, "a script exiting 42 gives vcpm 42, got " +
                                  std::to_string(f42.code) + ": " + f42.out);
    CHECK_MSG(f42.out.find("doomed") != std::string::npos,
              "the failing script's output still reaches the user: " + f42.out);
    auto boom = run(cd + g_vcpm + " run boom");
    CHECK_MSG(boom.code == 1, "a script exiting 1 (false) gives vcpm 1, got " +
                                  std::to_string(boom.code));
    auto killme = run(cd + g_vcpm + " run killme");
    CHECK_MSG(killme.code == 1,
              "a script killed by a signal exits 1, not a phantom 0: got " +
                  std::to_string(killme.code));
    // The same law through `vcpm test`: the manifest's test script exits 42.
    auto t42 = run(cd + g_vcpm + " test");
    CHECK_MSG(t42.code == 42, "vcpm test propagates the test script's 42, got " +
                                  std::to_string(t42.code) + ": " + t42.out);
}

// ---------------------------------------------------------------------------
// 2. env substitution: {deps_inc} / {deps_lib} (V9-R1)
// ---------------------------------------------------------------------------

// A fabricated vcpkg-channel install: two deps whose .pc files live under
// .dependencies/installed/<triplet>/lib/pkgconfig — the V3 layout, the V3
// resolution path. The dep names are deliberately NOT in alphabetical order
// (zeta/alpha): the substitution order must be NAME-sorted (the manifest
// model is a std::map), never insertion order.
static std::string make_subst_root(const std::string& name,
                                   const std::string& manifest,
                                   const std::vector<std::string>& deps) {
    const std::string root = make_root(name, manifest);
    const std::string pcdir =
        root + "/.dependencies/installed/x64-linux/lib/pkgconfig";
    for (const auto& dep : deps) {
        const std::string prefix = root + "/" + dep;
        write_file(pcdir + "/" + dep + ".pc",
                   "prefix=" + prefix + "\n" +
                       "Name: " + dep + "\n" +
                       "Description: fake dep for the V9 substitution tests\n" +
                       "Version: 1.0.0\n" +
                       "Cflags: -I${prefix}/include\n" +
                       "Libs: -L${prefix}/lib -l" + dep + "\n");
    }
    return root;
}

static void test_deps_token_substitution() {
    // Scripts-only fixture: zero targets, so the build is a no-op and the
    // substitution is the only thing under test. (The verbs fixture covers
    // build-first; link-line dep flags are the V3 contract, pinned there.)
    const std::string root = make_subst_root(
        "subst",
        R"JSON({
          "name": "subst",
          "deps": { "zeta": "1.0", "alpha": "1.0" },
          "scripts": {
            "start": "echo A={deps_inc} L={deps_lib} U={unknown_token}"
          }
        })JSON",
        {"zeta", "alpha"});
    const std::string cd = "cd " + root + " && ";

    auto r = run(cd + g_vcpm + " run start");
    CHECK_MSG(r.code == 0, "the substituted script runs: " + r.out);
    // {deps_inc}: both deps' pkg-config cflags, NAME-sorted (alpha before
    // zeta — the map order, not the declaration order).
    const std::string alpha_inc = "-I" + root + "/alpha/include";
    const std::string zeta_inc = "-I" + root + "/zeta/include";
    CHECK_MSG(r.out.find(alpha_inc) != std::string::npos &&
                  r.out.find(zeta_inc) != std::string::npos,
              "{deps_inc} carries both deps' include flags: " + r.out);
    CHECK_MSG(r.out.find(alpha_inc) < r.out.find(zeta_inc),
              "{deps_inc} is name-sorted (alpha before zeta), got: " + r.out);
    // {deps_lib}: both deps' link flags, same order law.
    const std::string alpha_lib = "-L" + root + "/alpha/lib -lalpha";
    const std::string zeta_lib = "-L" + root + "/zeta/lib -lzeta";
    CHECK_MSG(r.out.find(alpha_lib) != std::string::npos &&
                  r.out.find(zeta_lib) != std::string::npos,
              "{deps_lib} carries both deps' link flags: " + r.out);
    CHECK_MSG(r.out.find(alpha_lib) < r.out.find(zeta_lib),
              "{deps_lib} is name-sorted, got: " + r.out);
    // Unknown tokens pass through untouched: vcpm substitutes exactly two.
    CHECK_MSG(r.out.find("{unknown_token}") != std::string::npos,
              "an unknown {token} is left alone: " + r.out);

    // ONE LAW, EVERY ENTRY: `vcpm test` substitutes the same tokens.
    write_file(root + "/vcpm.json",
               R"JSON({
                 "name": "subst",
                 "deps": { "zeta": "1.0", "alpha": "1.0" },
                 "scripts": {
                   "test": "echo T={deps_lib} I={deps_inc}"
                 }
               })JSON");
    auto t = run(cd + g_vcpm + " test");
    CHECK_MSG(t.code == 0 && t.out.find(alpha_lib) != std::string::npos &&
                  t.out.find(zeta_lib) != std::string::npos,
              "vcpm test substitutes the same tokens: " + t.out);
}

static void test_deps_token_substitution_empty() {
    // No deps -> the tokens substitute to the EMPTY string: they vanish,
    // they do not linger as literal text.
    const std::string root = make_root(
        "subst-empty",
        R"JSON({
          "name": "subst-empty",
          "scripts": {
            "start": "echo A={deps_inc} L={deps_lib}"
          }
        })JSON");
    const std::string cd = "cd " + root + " && ";
    auto r = run(cd + g_vcpm + " run start");
    CHECK_MSG(r.code == 0, "a tokenless project still runs its script: " + r.out);
    // The tokens are gone: the output carries the exact line "A= L=" (the
    // merged output may open with ninja's banner — scan, don't assume).
    bool found_line = false;
    {
        size_t pos = 0;
        while (pos <= r.out.size()) {
            size_t nl = r.out.find('\n', pos);
            const std::string line = r.out.substr(
                pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (line == "A= L=") found_line = true;
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }
    CHECK_MSG(found_line,
              "without deps the tokens vanish (empty substitution), got: [" +
                  r.out + "]");
}

// ---------------------------------------------------------------------------
// 3. the defines schema field (V9-R2): meaning in, flags out. Top-level
//    "defines" is an array of strings; every entry rides EVERY app/lib/test
//    compile edge as -D<entry> (gcc family) — and NEVER a custom target (a
//    custom command is the user's own command line; vcpm imposes nothing).
//    The dogfood evidence is this very repo: json.hpp #errors without
//    JSON_DIAGNOSTIC_POSITIONS=1, so the repo-root vcpm.json MUST carry it
//    in defines — the field exists because the self-build demands it.
// ---------------------------------------------------------------------------

static void test_defines_validation() {
    const std::string root = make_root("defines-bad",
                                       R"JSON({"name": "x"})JSON");
    const std::string cd = "cd " + root + " && ";

    // A bare string is not an array: dies at parse time, naming the field.
    write_file(root + "/vcpm.json",
               R"JSON({"name": "x", "defines": "FOO=1"})JSON");
    auto r = run(cd + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.code != 0, "defines: a bare string is not an array");
    CHECK_MSG(r.out.find("defines") != std::string::npos,
              "the diagnostic names the field: " + r.out);

    // A non-string entry dies.
    write_file(root + "/vcpm.json",
               R"JSON({"name": "x", "defines": [42]})JSON");
    r = run(cd + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.code != 0, "defines: a numeric entry dies");
    CHECK_MSG(r.out.find("defines") != std::string::npos,
              "the diagnostic names the field: " + r.out);

    // An empty entry dies (same law as plugins: entries are non-empty).
    write_file(root + "/vcpm.json",
               R"JSON({"name": "x", "defines": ["FOO=1", ""]})JSON");
    r = run(cd + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.code != 0, "defines: an empty entry dies");

    // An empty array is valid: zero defines, no error.
    write_file(root + "/vcpm.json",
               R"JSON({"name": "x", "defines": [],
                      "targets": {"hello": {"type": "app",
                                            "src": ["hello.cpp"]}}})JSON");
    r = run(cd + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.code == 0,
              "defines: an empty array is valid (zero defines): " + r.out);

    // The closed top-level schema now enumerates defines.
    write_file(root + "/vcpm.json", R"JSON({"name": "x", "bogus": 1})JSON");
    r = run(cd + g_vcpm + " validate vcpm.json");
    CHECK_MSG(r.out.find("defines") != std::string::npos,
              "the unknown-field law enumerates defines: " + r.out);
}

static void test_defines_reach_compile_edges() {
    // One fixture, every compile-target type + the excluded one.
    const std::string root = make_root(
        "defines-e2e",
        R"JSON({
          "name": "defines-e2e",
          "defines": ["FOO=1", "BAR=2"],
          "targets": {
            "hello":  { "type": "app",  "src": ["hello.cpp"] },
            "tlib":   { "type": "lib",  "src": ["tlib.cpp"] },
            "ttest":  { "type": "test", "src": ["ttest.cpp"] },
            "ccustom": { "type": "custom", "cmd": "echo CUSTOM > {{out}}",
                         "outputs": ["ccustom.out"] }
          }
        })JSON");
    const std::string cd = "cd " + root + " && ";

    write_file(root + "/hello.cpp",
               "#ifdef FOO\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"foo=%d bar=%d\\n\", FOO, BAR); return 0; }\n"
               "#else\n"
               "int main() { return 1; }\n"
               "#endif\n");
    write_file(root + "/tlib.cpp",
               "#ifdef FOO\n"
               "int tlib_value() { return BAR; }\n"
               "#else\n"
               "#error \"the defines law died: FOO is undefined on a lib edge\"\n"
               "#endif\n");
    write_file(root + "/ttest.cpp",
               "#ifdef FOO\n"
               "int main() { return 0; }\n"
               "#else\n"
               "int main() { return 7; }\n"
               "#endif\n");

    auto b = run(cd + g_vcpm + " build");
    CHECK_MSG(b.code == 0, "the defines fixture builds: " + b.out);

    // The app binary proves the defines arrived (FOO=1, BAR=2 as integers).
    auto app = run("cd " + root + " && ./.build/bin/hello");
    CHECK_MSG(app.code == 0 && app.out.find("foo=1 bar=2") != std::string::npos,
              "defines reach the app compile edge: " + app.out);

    // The lib compiled (its #error would have killed the build otherwise).
    CHECK_MSG(file_exists(root + "/.build/bin/libtlib.a"),
              "defines reach the lib compile edge");

    // The test binary ran and exited 0 — its #else branch exits 7.
    auto t = run("cd " + root + " && ./.build/bin/ttest");
    CHECK_MSG(t.code == 0, "defines reach the test compile edge");

    // The generated ninja carries the defines, in declaration order...
    const std::string ninja_text = read_file(root + "/.build/build.ninja");
    CHECK_MSG(ninja_text.find("-DFOO=1 -DBAR=2") != std::string::npos,
              "build.ninja carries the defines in declaration order");

    // ...and the custom rule command does NOT: a custom command is the
    // user's own command line; vcpm imposes nothing on it.
    {
        const size_t at = ninja_text.find("rule custom_ccustom\n");
        CHECK_MSG(at != std::string::npos, "the custom rule exists");
        if (at != std::string::npos) {
            const size_t eol = ninja_text.find('\n', at);
            const size_t next_nl = ninja_text.find('\n', eol + 1);
            const std::string rule_block = ninja_text.substr(
                at, next_nl == std::string::npos ? std::string::npos
                                                 : next_nl - at);
            CHECK_MSG(rule_block.find("-DFOO=1") == std::string::npos,
                      "defines never ride a custom rule: " + rule_block);
        }
    }
}

// ---------------------------------------------------------------------------
// 4. self-hosting (V9-R2): the repo-root vcpm.json builds vcpm with vcpm.
//    The proof ladder: the manifest validates -> `vcpm build` lands
//    .build/bin/vcpm + .build/bin/vcpm-plugin-glsl -> the self-built CLI
//    works (--help, validate) -> a rebuild is a clean no-op -> the self-built
//    CLI passes the V1 contract suite (the deepest automatic proof).
// ---------------------------------------------------------------------------

static void test_self_hosting() {
    // Locate the repo root: walk up from the CLI binary's directory looking
    // for src/vcpm/main.cpp. No root (an installed binary, say) -> skip
    // honestly, no phantom checks.
    std::string root;
    {
        std::error_code ec;
        for (fs::path p = fs::path(g_vcpm).parent_path(); !p.empty();
             p = p.parent_path()) {
            if (fs::exists(p / "src/vcpm/main.cpp", ec)) {
                root = p.string();
                break;
            }
        }
        if (root.empty()) {
            for (fs::path p = fs::current_path(ec); !p.empty();
                 p = p.parent_path()) {
                if (fs::exists(p / "src/vcpm/main.cpp", ec)) {
                    root = p.string();
                    break;
                }
            }
        }
    }
    if (root.empty()) {
        std::printf("(self-hosting: no repo root found — skipped)\n");
        return;
    }
    const std::string cd = "cd " + root + " && ";

    // 4a: the repo-root manifest validates.
    auto v = run(cd + g_vcpm + " validate vcpm.json");
    CHECK_MSG(v.code == 0, "the repo-root vcpm.json validates: " + v.out);

    // 4b: vcpm build lands the real binaries.
    auto b = run(cd + g_vcpm + " build");
    CHECK_MSG(b.code == 0, "vcpm build at the repo root succeeds: " + b.out);
    CHECK_MSG(file_exists(root + "/.build/bin/vcpm"),
              "the self-built CLI exists");
    CHECK_MSG(file_exists(root + "/.build/bin/vcpm-plugin-glsl"),
              "the self-built GLSL plugin exists");

    // 4c: the self-built CLI works.
    auto h = run("cd " + root + " && ./.build/bin/vcpm --help");
    CHECK_MSG(h.code == 0, "the self-built CLI answers --help");
    auto v2 = run("cd " + root + " && ./.build/bin/vcpm validate vcpm.json");
    CHECK_MSG(v2.code == 0, "the self-built CLI validates the manifest");

    // 4d: a rebuild is a clean no-op (the depfile law: nothing to do).
    auto b2 = run(cd + g_vcpm + " build");
    CHECK_MSG(b2.code == 0, "a rebuild is a clean no-op");

    // 4e: the self-built CLI passes the V1 contract suite — the binary vcpm
    //     built passes the manifest law. (test_v1 has no recursion vector:
    //     its fixtures are all /tmp-local.)
    if (file_exists(root + "/.build/bin/test_v1_manifest")) {
        auto t = run("cd " + root +
                     " && ./.build/bin/test_v1_manifest ./.build/bin/vcpm");
        CHECK_MSG(t.code == 0,
                  "the self-built CLI passes the V1 suite: " + t.out);
    }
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
    if (g_tmp.empty()) return harness::summary("test_v9_selfhost");

    test_custom_script_verbs();
    test_deps_token_substitution();
    test_deps_token_substitution_empty();
    test_defines_validation();
    test_defines_reach_compile_edges();
    test_self_hosting();

    return harness::summary("test_v9_selfhost");
}