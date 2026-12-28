// tests/test_cross.cpp — cross-compilation, platform conditionals
//
// The laws pinned here, each a claim the implementation must honor:
//   1. DECLARATIVE "when" BLOCKS — a target may carry "when": an ARRAY of
//      platform blocks. Each block is a CLOSED shape: optional predicates
//      os/arch/triple (each an ARRAY OF STRINGS — a block matches when the
//      target platform appears in ANY predicate list) merge src/defines/
//      deps/systemLibs into the target when the predicate MATCHES the target
//      platform. No imperative control flow in the manifest, ever — a block
//      is data, evaluated against the platform, or it is not.
//   2. THE MERGE LAW, OBSERVED — on the native platform (this host), a
//      matching block's src compiles (a symbol defined ONLY in the block's
//      sources resolves at link); a NON-matching block's src is EXCLUDED (a
//      ghost file listed under os:["windows"] never reaches ninja, or the
//      build dies). One manifest, two blocks, one oracle: the build lives
//      iff exclusion works AND inclusion works.
//   3. DEFINES MERGE — a matching block's defines ride every compiled edge
//      of that target; a non-matching block's defines do not exist.
//   4. CAMELCASE LAW — the block's wire members are camelCase
//      (systemLibs), the law governs the wire, mapping at parse.
//   5. THE PARSE LAW — "when" must be an array; every block member closed;
//      predicates are arrays of strings; merge fields have their wire
//      shapes (src/defines/systemLibs arrays of strings, deps an object).
//      Anything else dies at parse time with a positional diagnostic.
//   6. A TARGET WITHOUT "when" IS UNCHANGED — the conditional axis is
//      additive; the native default build keeps its exact behavior.
//   7. THE TARGET AXIS — --target <triple|path>, --target=<...>
//      and VCPM_TARGET resolve a CLOSED toolchain schema (triple required,
//      at least one compiler, unknown fields die naming the field). Builtin
//      triples synthesize their compiler names and PROBES them against PATH
//      (a name is a promise, PATH is the judge). The resolved profile's
//      triple becomes the platform identity for "when" predicates — a block
//      keyed on the DECLARED triple merges; one keyed on another dies out.
//   8. THE CROSS LAYOUT — with --target, the WHOLE build tree moves
//      to .build/<triple>/ (build.ninja, obj/, bin/, compile DB) so native
//      and cross incremental caches never clobber each other; the emitted
//      graph names the DECLARED cross toolchain on every app/lib/test edge
//      (the recorder log is the proof), and the profile's cflags/ldflags
//      ride those edges. Native (no axis): .build/ exactly as before. A triple
//      is a single path component — "a/b" and "../evil" die at parse.
//   9. THE TRIPLET WIRE — install accepts the axis: the profile's
//      vcpkg_triplet IS the wire (--triplet=<it> rides the vcpkg call, the
//      shim record is the proof); an undeclared vcpkg_triplet leaves the
//      wire to vcpkg's own default (vcpkg decides, vcpm discovers); "none"
//      is a bypass that refuses vcpkg-channel deps naming the field, before
//      any artifact; the shape law extends (vcpkg_triplet is a single path
//      component too). Native (no axis): the wire is unchanged.
//   10. THE EMULATOR LAW + THE SKIP LAW — vcpm test's pattern
//      path is the ONLY place vcpm LAUNCHES target artifacts; under the
//      axis the profile's word is the law: a declared "emulator" routes
//      every matched binary through it (the emulator string is shell —
//      its arguments ride word-split, the fake emulator's argv record is
//      the proof); a CROSS target (profile triple ≠ the host's own
//      dumpmachine) with NO emulator reports [SKIPPED: cross-target
//      without emulator] cleanly — the build still happened, selection is
//      moot. Native (triple == host's) runs direct; no axis: unchanged.
//      The pattern path's axis strip: --target reaches the resolver on
//      EVERY test form (it used to die as "no test binaries match").
//   11. THE DEPS MERGE CHANNEL — a target "when" block's "deps"
//      fold into the project's external dep set when the predicate matches
//      the target platform identity: FIRST-WINS (the merge_path_deps law —
//      one package, one constraint), vcpkg-channel form. The install wire
//      NAMES the merged dep; a NON-matching block's deps never enter; the
//      build resolves the merged dep through real pkg-config (the
//      fabrication is the oracle: fakelib.pc + libfakelib.a, the app links).
//   12. THE SYSLIBS MERGE CHANNEL — a target "when" block's
//      "systemLibs" fold into the TARGET's own link layer when the predicate
//      matches the target platform identity: bare names become -l flags on
//      the target's link edges (app/test/solink; a static archive has no
//      link step — structural exclusion, the custom/defines precedent).
//      The matching block's libs link AND run (the fabricated archive is
//      the oracle: LIBRARY_PATH is gcc's own -l search path, probed); a
//      NON-matching block's libs never reach the link edge; the profile's
//      os swaps them under the axis (the death names the flag — proof it
//      rode the real link command line).
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include "vcpm/manifest.hpp"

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

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

// True iff some line of a recorder log carries BOTH needles — line-level
// conjunction: a compile line and a link line must never be conflated.
static bool logged_pair(const std::string& log_path, const std::string& a,
                        const std::string& b) {
    const std::string all = read_file(log_path);
    std::size_t pos = 0;
    while (true) {
        const std::size_t nl = all.find('\n', pos);
        const std::string line =
            all.substr(pos, nl == std::string::npos ? std::string::npos
                                                    : nl - pos);
        if (line.find(a) != std::string::npos &&
            line.find(b) != std::string::npos)
            return true;
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return false;
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------------------
// 1. THE PARSE LAW — closed shapes at the wire, positional diagnostics
// ---------------------------------------------------------------------------

static const char* const k_min_app = R"JSON({
  "name": "whenparse",
  "std": "c++20",
  "targets": {
    "app": {
      "type": "app",
      "src": ["src/main.cpp"],
      "when": WHEN_VALUE
    }
  }
})JSON";

// validate() must ACCEPT (zero diagnostics) / DIE (nonzero diagnostics).
static void expect_accept(const std::string& text, const std::string& claim) {
    const auto vr = vcpm::manifest::validate(text, "vcpm.json");
    if (vr.ok) {
        CHECK(true);
        return;
    }
    CHECK_MSG(false, "accepted: " + claim + " — got: " +
                         (vr.errors.empty() ? std::string("<none>")
                                            : vr.errors[0].message));
}

// validate() must REJECT the manifest, and the diagnostics must carry every
// needle (house idiom, test_registries.cpp:83 — the total-parser law:
// positional, precise, never silent).
static void expect_die(const std::string& text,
                       const std::vector<std::string>& needles,
                       const std::string& claim) {
    const auto vr = vcpm::manifest::validate(text, "vcpm.json");
    if (vr.ok) {
        CHECK_MSG(false, "rejected: " + claim + " — but it was ACCEPTED");
        return;
    }
    bool needles_ok = true;
    for (const auto& n : needles) {
        bool found = false;
        for (const auto& e : vr.errors)
            if (e.message.find(n) != std::string::npos) found = true;
        if (!found) needles_ok = false;
    }
    CHECK_MSG(needles_ok, "rejected: " + claim + " — diagnostic missing a "
                              "needle; got: " +
                              (vr.errors.empty() ? std::string("<none>")
                                                 : vr.errors[0].message));
}

static std::string with_when(const std::string& when_value) {
    std::string s = k_min_app;
    const std::string token = "WHEN_VALUE";
    size_t pos = 0;
    while ((pos = s.find(token, pos)) != std::string::npos) {
        s.replace(pos, token.size(), when_value);
        pos += when_value.size();
    }
    return s;
}

static void test_parse_laws() {
    // The well-formed shapes (the spec's own example, distilled).
    expect_accept(with_when("[]"), "empty when array");
    expect_accept(
        with_when("[{\"os\": [\"linux\"], \"src\": [\"src/p/*.cpp\"]}]"),
        "os predicate + src merge");
    expect_accept(
        with_when("[{\"os\": [\"linux\"], \"arch\": [\"x86_64\"], "
                  "\"triple\": [\"x86_64-pc-linux-gnu\"], "
                  "\"defines\": [\"X=1\"], \"deps\": {\"zlib\": \">=1.0\"}, "
                  "\"systemLibs\": [\"m\"]}]"),
        "full block, every member");
    expect_accept(with_when("[{}]"), "empty block (no predicates = unconditional)");

    // The closed shape, enforced.
    expect_die(with_when("\"linux\""), {"when"}, "when not an array");
    expect_die(with_when("[true]"), {"when"}, "block not an object");
    expect_die(with_when("[{\"os\": \"linux\"}]"), {"os"},
               "os predicate not an array");
    expect_die(with_when("[{\"os\": [123]}]"), {"os"},
               "os predicate not a string");
    expect_die(with_when("[{\"bogus\": []}]"), {"bogus", "unknown field"},
               "unknown block member");
    expect_die(with_when("[{\"src\": \"main.cpp\"}]"), {"src"},
               "src not an array");
    expect_die(with_when("[{\"defines\": \"X=1\"}]"), {"defines"},
               "defines not an array");
    expect_die(with_when("[{\"deps\": \"zlib\"}]"), {"deps"},
               "deps not an object");
    expect_die(with_when("[{\"systemLibs\": \"m\"}]"), {"systemLibs"},
               "systemLibs not an array");
    expect_die(with_when("[{\"os\": [\"linux\"], \"src\": [\"a\"], "
                         "\"systemLibs\": [\"m\"], \"bogus\": 1}]"),
               {"bogus", "unknown field"},
               "one bad member among good ones");
}

// ---------------------------------------------------------------------------
// 2/3. THE MERGE LAW — observed end-to-end on the native platform
// ---------------------------------------------------------------------------

// The exclusion oracle: a NON-matching block's src carries a file that cannot
// compile on THIS host (#include <windows.h>). If the predicate leaks, the
// build dies with the compiler's own words; if the exclusion works, the file
// never reaches ninja and the build lives. Ghost files alone would NOT prove
// exclusion — a glob that matches nothing could silently contribute zero
// objects — so the bomb must be a file that EXISTS and would FAIL if seen.
static void test_merge_laws() {
    // Inclusion: a matching block's src MERGES (the banner symbol resolves
    // at link) and its defines ride the compiled edges (marker-on). The same
    // manifest carries a windows-only compile bomb: the build lives iff the
    // predicate EXCLUDES it too. One oracle, two laws.
    {
        const std::string root = "/tmp/vcpm-v14-merge-ok";
        std::filesystem::remove_all(root);
        write_file(root + "/src/main.cpp", R"CPP(
#include <cstdio>
extern const char* platform_banner();
int main() {
#ifdef VCPM_WHEN_MARKER
    std::printf("%s|marker-on\n", platform_banner());
#else
    std::printf("%s|marker-off\n", platform_banner());
#endif
    return 0;
}
)CPP");
        write_file(root + "/src/platform.cpp", R"CPP(
const char* platform_banner() { return "plain"; }
)CPP");
        write_file(root + "/src/win32_only.cpp",
                  "#include <windows.h>\nint win32_never_compiles_here() { return 0; }\n");
        // The matching block rides the HOST's own os word (uname's own
        // answer — vcpm's predicate axis); the windows bomb never matches
        // either box. A hardcoded "linux" folds NOTHING on a Mac.
        const std::string when =
            "[{\"os\": [\"" + harness::host_os_word() +
            "\"], \"src\": [\"src/platform.cpp\"], "
            "\"defines\": [\"VCPM_WHEN_MARKER=1\"]}, "
            "{\"os\": [\"windows\"], \"src\": [\"src/win32_only.cpp\"], "
            "\"defines\": [\"GHOST=1\"]}]";
        const std::string manifest = std::string("{\n") +
            "  \"name\": \"whencross\",\n"
            "  \"std\": \"c++20\",\n"
            "  \"warnings\": true,\n"
            "  \"targets\": {\n"
            "    \"app\": {\n"
            "      \"type\": \"app\",\n"
            "      \"src\": [\"src/main.cpp\"],\n"
            "      \"when\": " + when + "\n"
            "    }\n"
            "  }\n"
            "}\n";
        write_file(root + "/vcpm.json", manifest);
        const auto r = run("cd '" + root + "' && '" + g_vcpm + "' build");
        CHECK_EQ(r.code, 0);
        CHECK_MSG(!contains(r.out, "windows.h"),
                  "the windows compile bomb never reached the compiler");
        const auto b = run("cd '" + root + "' && .build/bin/app");
        CHECK_EQ(b.code, 0);
        CHECK_MSG(contains(trim(b.out), "plain|marker-on"),
                  "matching block merged src AND defines — got: " +
                      trim(b.out));
    }

    // The exclusion oracle, sharpened: a non-matching block's COMPILE BOMB
    // and its defines must both stay out. The self-contained main has no
    // external symbols — the build lives iff the bomb is excluded, and prints
    // marker-off iff the block's defines are absent.
    {
        const std::string root = "/tmp/vcpm-v14-exclude";
        std::filesystem::remove_all(root);
        write_file(root + "/src/main.cpp",
                  "#include <cstdio>\n"
                  "int main() {\n"
                  "#ifdef VCPM_WHEN_MARKER\n"
                  "    std::printf(\"marker-on\\n\");\n"
                  "#else\n"
                  "    std::printf(\"marker-off\\n\");\n"
                  "#endif\n"
                  "    return 0;\n"
                  "}\n");
        write_file(root + "/src/win32_only.cpp",
                  "#include <windows.h>\nint win32_never_compiles_here() { return 0; }\n");
        const std::string when =
            "[{\"os\": [\"windows\"], \"src\": [\"src/win32_only.cpp\"], "
            "\"defines\": [\"VCPM_WHEN_MARKER=1\"]}]";
        const std::string manifest = std::string("{\n") +
            "  \"name\": \"whenexclude\",\n"
            "  \"std\": \"c++20\",\n"
            "  \"targets\": {\n"
            "    \"app\": {\n"
            "      \"type\": \"app\",\n"
            "      \"src\": [\"src/main.cpp\"],\n"
            "      \"when\": " + when + "\n"
            "    }\n"
            "  }\n"
            "}\n";
        write_file(root + "/vcpm.json", manifest);
        const auto r = run("cd '" + root + "' && '" + g_vcpm + "' build");
        CHECK_EQ(r.code, 0);
        const auto b = run("cd '" + root + "' && .build/bin/app");
        CHECK_EQ(b.code, 0);
        CHECK_EQ(trim(b.out), std::string("marker-off"));
    }

    // 6. A target WITHOUT "when" is unchanged (characterization).
    {
        const std::string root = "/tmp/vcpm-v14-nowhen";
        std::filesystem::remove_all(root);
        const std::string manifest =
            std::string("{\n") +
            "  \"name\": \"plain\",\n"
            "  \"std\": \"c++20\",\n"
            "  \"targets\": {\n"
            "    \"app\": {\n"
            "      \"type\": \"app\",\n"
            "      \"src\": [\"src/main.cpp\"]\n"
            "    }\n"
            "  }\n"
            "}\n";
        write_file(root + "/vcpm.json", manifest);
        write_file(root + "/src/main.cpp",
                  "#include <cstdio>\nint main(){std::printf(\"plain-ok\\n\");return 0;}\n");
        const auto r = run("cd '" + root + "' && '" + g_vcpm + "' build");
        CHECK_EQ(r.code, 0);
        const auto b = run("cd '" + root + "' && .build/bin/app");
        CHECK_EQ(b.code, 0);
        CHECK_EQ(trim(b.out), std::string("plain-ok"));
    }
}

// ---------------------------------------------------------------------------
// 7. THE TARGET AXIS — --target flag, VCPM_TARGET env, closed
//    toolchain JSON schema, builtin triple resolution
// ---------------------------------------------------------------------------

// Build one target-axis command line: the env assignment (sh prefix form,
// house idiom) + the flag form, verbatim. VCPM_TARGET is unset at section
// start: the shell's env never leaks in.
static proc_result run_target(const std::string& root,
                              const std::string& flag_form,
                              const std::string& env_value,
                              const std::string& verb = "build") {
    std::string cmd = "cd '" + root + "' && ";
    if (!env_value.empty()) cmd += "VCPM_TARGET='" + env_value + "' ";
    cmd += "'" + g_vcpm + "' " + verb;
    if (!flag_form.empty()) cmd += " " + flag_form;
    return run(cmd);
}

static void test_target_laws() {
    const std::string root = "/tmp/vcpm-v14-target";
    std::filesystem::remove_all(root);
    unsetenv("VCPM_TARGET"); // hermetic: the shell's env never leaks in

    // The valid toolchain: a DECLARED identity (custom triple) riding the
    // host compilers — every accept claim rides this file.
    const std::string tc_ok = root + "/toolchain-ok.json";
    write_file(tc_ok, R"JSON({
  "triple": "fake-console-triple",
  "os": "linux",
  "arch": "x86_64",
  "cxx": "g++",
  "ar": "ar",
  "cflags": ["-DFROM_TOOLCHAIN=1"],
  "ldflags": [],
  "emulator": "",
  "run_artifact_ext": ""
})JSON");

    // The manifest: the triple predicate is the oracle. A block keyed on the
    // DECLARED triple merges (banner symbol resolves, define marker-on); a
    // block keyed on ANOTHER triple must be excluded — its src is a compile
    // bomb (#include <windows.h>) that fails on THIS host. One build, two
    // laws: inclusion of the matching block, exclusion of the non-matching.
    write_file(root + "/src/main.cpp", R"CPP(
#include <cstdio>
extern const char* platform_banner();
int main() {
#ifdef VCPM_WHEN_MARKER
    std::printf("%s|marker-on\n", platform_banner());
#else
    std::printf("%s|marker-off\n", platform_banner());
#endif
    return 0;
}
)CPP");
    write_file(root + "/src/platform.cpp",
              "const char* platform_banner() { return \"fake\"; }\n");
    write_file(root + "/src/win32_only.cpp",
              "#include <windows.h>\nint win32_never_compiles_here() { return 0; }\n");
    const std::string when_axis =
        "[{\"triple\": [\"fake-console-triple\"], "
        "\"src\": [\"src/platform.cpp\"], "
        "\"defines\": [\"VCPM_WHEN_MARKER=1\"]}, "
        "{\"triple\": [\"other-console-triple\"], "
        "\"src\": [\"src/win32_only.cpp\"]}]";
    const std::string manifest = std::string("{\n") +
        "  \"name\": \"targetaxis\",\n"
        "  \"std\": \"c++20\",\n"
        "  \"targets\": {\n"
        "    \"app\": {\n"
        "      \"type\": \"app\",\n"
        "      \"src\": [\"src/main.cpp\"],\n"
        "      \"when\": " + when_axis + "\n"
        "    }\n"
        "  }\n"
        "}\n";
    write_file(root + "/vcpm.json", manifest);

    // --- DIE claims: the axis resolves or dies loudly — never silently ---

    {   // 1. An unknown triple dies NAMING THE SPEC VERBATIM.
        const auto r = run_target(root, "--target 'bogus-triple-name'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "bogus-triple-name"),
                  "unknown --target names the spec verbatim — got: " + trim(r.out));
    }
    {   // 2. The path form (contains '/') pointing at nothing dies naming
        //     the path — the plugin path_form law, same classification.
        const auto r =
            run_target(root, "--target '" + root + "/no-such-toolchain.json'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "no-such-toolchain.json"),
                  "missing toolchain file names the path — got: " + trim(r.out));
    }
    {   // 3. The closed schema: an unknown field dies naming the field.
        const std::string tc = root + "/tc-bogus-field.json";
        write_file(tc, R"JSON({
  "triple": "t",
  "cxx": "g++",
  "bogus": 1
})JSON");
        const auto r = run_target(root, "--target '" + tc + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "bogus"),
                  "unknown toolchain field named — got: " + trim(r.out));
        CHECK_MSG(contains(r.out, "unknown field"),
                  "die says 'unknown field' — got: " + trim(r.out));
    }
    {   // 4. cflags is an array of strings, never a bare string.
        const std::string tc = root + "/tc-cflags-string.json";
        write_file(tc, R"JSON({
  "triple": "t",
  "cxx": "g++",
  "cflags": "-DX=1"
})JSON");
        const auto r = run_target(root, "--target '" + tc + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "cflags"),
                  "cflags type die names the field — got: " + trim(r.out));
    }
    {   // 5. triple is REQUIRED — it names the .build/<triple>/ layout.
        const std::string tc = root + "/tc-no-triple.json";
        write_file(tc, R"JSON({
  "cxx": "g++"
})JSON");
        const auto r = run_target(root, "--target '" + tc + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "triple"),
                  "missing triple dies naming it — got: " + trim(r.out));
    }
    {   // 6. At least one compiler is required — a toolchain with no cc and
        //     no cxx builds nothing, so it dies at resolution.
        const std::string tc = root + "/tc-no-compiler.json";
        write_file(tc, R"JSON({
  "triple": "t"
})JSON");
        const auto r = run_target(root, "--target '" + tc + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "cc") && contains(r.out, "cxx"),
                  "missing compiler dies naming cc/cxx — got: " + trim(r.out));
    }
    {   // 7. A DECLARED compiler must EXIST — probe, don't hope. The name
        //     is the needle: the diagnostic quotes it verbatim.
        const std::string tc = root + "/tc-ghost-compiler.json";
        write_file(tc, R"JSON({
  "triple": "t",
  "cxx": "no-such-cross-g++-42"
})JSON");
        const auto r = run_target(root, "--target '" + tc + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "no-such-cross-g++-42"),
                  "ghost compiler named verbatim — got: " + trim(r.out));
    }
    {   // 8. A BUILTIN triple synthesizes its compiler names and PROBES them.
        //     Hermetic PATH (only a g++ symlink) guarantees the mingw
        //     compiler is absent on THIS box — the die names the exact
        //     command the builtin table synthesized, whatever is installed.
        const std::string hbin = "/tmp/vcpm-v14-hermetic-bin";
        std::filesystem::remove_all(hbin);
        std::filesystem::create_directories(hbin);
        const auto w = run("command -v g++");
        CHECK_EQ(w.code, 0);
        std::error_code ec;
        std::filesystem::create_symlink(trim(w.out), hbin + "/g++", ec);
        CHECK_MSG(!ec, "hermetic g++ symlink created");
        const char* saved_path = getenv("PATH");
        const std::string saved = saved_path ? saved_path : "";
        setenv("PATH", hbin.c_str(), 1);
        const auto r = run_target(root, "--target 'x86_64-w64-mingw32'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "x86_64-w64-mingw32-g++"),
                  "builtin mingw die names its synthesized compiler — got: " +
                      trim(r.out));
        setenv("PATH", saved.c_str(), 1);
        std::filesystem::remove_all(hbin);
    }
    {   // 9. VCPM_TARGET rides the SAME resolution law as the flag.
        const auto r = run_target(root, "", "bogus-triple-name");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "bogus-triple-name"),
                  "env target names the spec verbatim — got: " + trim(r.out));
        unsetenv("VCPM_TARGET");
    }
    {   // 10. Malformed JSON: the TOTAL parser's positional diagnostic.
        const std::string tc = root + "/tc-malformed.json";
        write_file(tc, "{not json at all");
        const auto r = run_target(root, "--target '" + tc + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "error:"),
                  "malformed toolchain JSON dies with 'error:' — got: " +
                      trim(r.out));
    }
    {   // 11. --target with no value dies naming the flag.
        const auto r = run_target(root, "--target", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "--target"),
                  "valueless --target names itself — got: " + trim(r.out));
    }

    // --- ACCEPT claims: the axis flows through the whole pipeline ---

    {   // 12. THE TRIPLE-AXIS ORACLE: the declared profile triple drives the
        //     "when" predicate — matching block merges (marker-on), the
        //     other-triple compile bomb never reaches the compiler, and the
        //     native layout (.build/bin/app) is unchanged until the cross
        //     layout says so.
        const auto r = run_target(root, "--target '" + tc_ok + "'", "");
        CHECK_EQ(r.code, 0);
        CHECK_MSG(!contains(r.out, "windows.h"),
                  "the other-triple bomb never reached the compiler");
        // Law: with the axis live the WHOLE tree lives under
        // .build/<triple>/ — the native path is never born.
        const auto b = run("cd '" + root +
                           "' && .build/fake-console-triple/bin/app");
        CHECK_EQ(b.code, 0);
        CHECK_MSG(contains(trim(b.out), "fake|marker-on"),
                  "declared triple merged its block — got: " + trim(b.out));
    }
    {   // 13. VCPM_TARGET is the flag's equal.
        const auto r = run_target(root, "", tc_ok);
        CHECK_EQ(r.code, 0);
        unsetenv("VCPM_TARGET");
    }
    {   // 14. The flag BEATS the env: a bogus VCPM_TARGET never poisons a
        //     valid --target.
        const auto r = run_target(root, "--target '" + tc_ok + "'",
                                   "bogus-triple-name");
        CHECK_EQ(r.code, 0);
        unsetenv("VCPM_TARGET");
    }
    {   // 15. The --target=VALUE equals form works identically.
        const auto r = run_target(root, "--target='" + tc_ok + "'", "");
        CHECK_EQ(r.code, 0);
    }
    {   // 16. compdb accepts the axis (its own flag scan rejects unknown
        //     '--' flags — --target must be a known citizen there too).
        const auto ok = run_target(root, "--target '" + tc_ok + "'", "", "compdb");
        CHECK_EQ(ok.code, 0);
        const auto bad = run_target(root, "--target 'bogus-triple-name'", "",
                                     "compdb");
        CHECK_EQ(bad.code, 1);
        CHECK_MSG(contains(bad.out, "bogus-triple-name"),
                  "compdb unknown target names the spec — got: " + trim(bad.out));
    }
}

// ---------------------------------------------------------------------------
// 8. THE CROSS LAYOUT LAWS — .build/<triple>/ tree + host/target
//    split: the DECLARED cross compilers run every target edge (the recorder
//    is the proof), objects never clobber the native cache, profile
//    cflags/ldflags ride their edges, and native stays EXACTLY as before.
// ---------------------------------------------------------------------------

static void test_cross_layout_laws() {
    const std::string root = "/tmp/vcpm-v14-r3";
    const std::string hbin = "/tmp/vcpm-v14-r3-hermetic-bin";
    std::filesystem::remove_all(root);
    std::filesystem::remove_all(hbin);
    unsetenv("VCPM_TARGET");

    // The hermetic fake cross toolchain: record every invocation, then
    // delegate to the real host tool. The log is the proof — the emitted
    // ninja may lie; the recorder cannot.
    std::filesystem::create_directories(hbin);
    write_file(hbin + "/fake-cross-g++",
               "#!/bin/sh\nprintf 'CXX %s\\n' \"$*\" >> '" + root +
                   "/calls-cxx.log'\nexec g++ \"$@\"\n");
    write_file(hbin + "/fake-cross-ar",
               "#!/bin/sh\nprintf 'AR %s\\n' \"$*\" >> '" + root +
                   "/calls-ar.log'\nexec ar \"$@\"\n");
    const auto chm = run("chmod 755 '" + hbin + "/fake-cross-g++' '" +
                         hbin + "/fake-cross-ar'");
    CHECK_EQ(chm.code, 0);

    // Hermetic PATH bubble: fake toolchain FIRST (the probe must find it),
    // real tools reachable behind (the wrappers exec them).
    const char* saved_path = getenv("PATH");
    const std::string saved = saved_path ? saved_path : "";
    setenv("PATH", (hbin + ":" + saved).c_str(), 1);

    const std::string tc = root + "/toolchain-cross.json";
    write_file(tc, R"JSON({
  "triple": "fake-cross-triple",
  "os": "linux",
  "arch": "x86_64",
  "cxx": "fake-cross-g++",
  "ar": "fake-cross-ar",
  "cflags": ["-DFROM_CROSS_TC=1"],
  "ldflags": ["-L/tmp/vcpm-v14-r3-ldmark"]
})JSON");

    write_file(root + "/src/crosslib.cpp",
               "int cross_lib_value() { return 42; }\n");
    write_file(root + "/src/main.cpp", R"CPP(
#include <cstdio>
int cross_lib_value();
int main() { std::printf("cross-app|%d\n", cross_lib_value()); return 0; }
)CPP");
    write_file(root + "/vcpm.json", std::string("{\n") +
        "  \"name\": \"crosslayout\",\n" +
        "  \"std\": \"c++20\",\n" +
        "  \"targets\": {\n" +
        "    \"crosslib\": {\"type\": \"lib\", \"linkage\": \"static\"," +
        " \"src\": [\"src/crosslib.cpp\"]},\n" +
        "    \"app\": {\"type\": \"app\", \"src\": [\"src/main.cpp\"]," +
        " \"deps\": [\"crosslib\"]}\n" +
        "  }\n" +
        "}\n");

    // --- 1. The cross build: exit 0; the WHOLE tree moves ---------------
    const auto b = run_target(root, "--target '" + tc + "'", "");
    CHECK_MSG(b.code == 0, "cross build exits 0 — got: " + trim(b.out));

    // 2. .build/<triple>/ holds the tree; the native .build/build.ninja
    //    was never born — there is no clobber path at all.
    CHECK_MSG(std::filesystem::exists(
                  root + "/.build/fake-cross-triple/build.ninja"),
              "cross build.ninja lives under .build/<triple>/");
    CHECK_MSG(!std::filesystem::exists(root + "/.build/build.ninja"),
              "native build.ninja never born under a cross axis");

    // 3. Objects land under the triple tree; .build/obj/ does not exist.
    CHECK_MSG(std::filesystem::exists(
                  root + "/.build/fake-cross-triple/obj/crosslib/src/"
                  "crosslib.o"),
              "cross object under .build/<triple>/obj/");
    CHECK_MSG(!std::filesystem::exists(root + "/.build/obj"),
              "native .build/obj/ untouched by a cross build");

    // 4. The product RUNS (the wrappers delegate to the host tool, so the
    //    "cross" binary is a host binary — the split being proven is WHICH
    //    compiler ran, not the artifact's final destination).
    const auto app = run("cd '" + root +
                         "' && .build/fake-cross-triple/bin/app");
    CHECK_MSG(app.code == 0 && contains(trim(app.out), "cross-app|42"),
              "cross-tree app runs — got: " + trim(app.out));

    // 5. The emitted graph NAMES the declared cross toolchain, and the
    //    profile's cflags/ldflags ride their edges.
    const std::string nf =
        read_file(root + "/.build/fake-cross-triple/build.ninja");
    CHECK_MSG(contains(nf, "fake-cross-g++"),
              "cxx/link edges invoke the declared target compiler");
    CHECK_MSG(contains(nf, "fake-cross-ar"),
              "ar edge invokes the declared target archiver");
    CHECK_MSG(contains(nf, "-DFROM_CROSS_TC=1"),
              "profile cflags ride the compile edges");
    CHECK_MSG(contains(nf, "-L/tmp/vcpm-v14-r3-ldmark"),
              "profile ldflags ride the link edges");

    // 6. The RECORDER proves execution, not just text.
    CHECK_MSG(logged_pair(root + "/calls-cxx.log", "-DFROM_CROSS_TC=1",
                          "crosslib.cpp"),
              "compile of the lib source carried the profile cflag");
    CHECK_MSG(contains(read_file(root + "/calls-ar.log"), "libcrosslib.a"),
              "the ar edge ran through the declared archiver");
    CHECK_MSG(logged_pair(root + "/calls-cxx.log", "-o",
                          "-L/tmp/vcpm-v14-r3-ldmark"),
              "a link line carries -o AND the profile ldflag");

    // 7. NATIVE CHARACTERIZATION: no axis -> .build/obj/ exactly as before,
    //    the cross tree survives untouched, the native graph never names
    //    the fake toolchain.
    const auto n = run_target(root, "", "");
    CHECK_MSG(n.code == 0, "native build still exits 0 — got: " + trim(n.out));
    CHECK_MSG(std::filesystem::exists(root + "/.build/build.ninja") &&
                  std::filesystem::exists(root + "/.build/obj"),
              "native tree lives at .build/ unchanged");
    CHECK_MSG(std::filesystem::exists(
                  root + "/.build/fake-cross-triple/obj/crosslib/src/"
                  "crosslib.o"),
              "cross objects survive a native build (no clobber)");
    const std::string nnf = read_file(root + "/.build/build.ninja");
    CHECK_MSG(!contains(nnf, "fake-cross"),
              "native graph names only the host toolchain");
    const auto napp = run("cd '" + root + "' && .build/bin/app");
    CHECK_MSG(napp.code == 0 && contains(trim(napp.out), "cross-app|42"),
              "native app runs — got: " + trim(napp.out));

    // 8. THE TRIPLE IS A PATH COMPONENT: "a/b" and "../evil" die at parse,
    //    naming the offending triple (the layout law refuses escapes).
    {
        const std::string bad = root + "/tc-slash-triple.json";
        write_file(bad, R"JSON({
  "triple": "a/b",
  "cxx": "g++"
})JSON");
        const auto r = run_target(root, "--target '" + bad + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "a/b"),
                  "slash-triple dies naming it — got: " + trim(r.out));
    }
    {
        const std::string bad = root + "/tc-dotdot-triple.json";
        write_file(bad, R"JSON({
  "triple": "../evil",
  "cxx": "g++"
})JSON");
        const auto r = run_target(root, "--target '" + bad + "'", "");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "../evil"),
                  "dot-dot triple dies naming it — got: " + trim(r.out));
    }

    // 9. compdb honors the axis: the DB is born under the triple tree.
    const auto cd = run_target(root, "--target '" + tc + "'", "", "compdb");
    CHECK_MSG(cd.code == 0, "compdb under axis exits 0 — got: " + trim(cd.out));
    CHECK_MSG(std::filesystem::exists(
                  root + "/.build/fake-cross-triple/compile_commands.json"),
              "cross compile DB born under .build/<triple>/");

    setenv("PATH", saved.c_str(), 1);
    std::filesystem::remove_all(hbin);
}

// ---------------------------------------------------------------------------
// 9. THE TRIPLET WIRE — install + the axis: the profile's
//    vcpkg_triplet is the WIRE law (--triplet=<it> on the vcpkg call), the
//    fake vcpkg's record is the proof, "none" is a named bypass, and the
//    shape law extends to the triplet vcpkg names. Native: unchanged wire.
// ---------------------------------------------------------------------------

static void test_triplet_wire() {
    const std::string root = "/tmp/vcpm-v14-r4";
    const std::string shim_dir = "/tmp/vcpm-v14-r4-shim";
    const std::string hbin = "/tmp/vcpm-v14-r4-bin";
    const std::string rec = root + "/vcpkg-record";
    std::filesystem::remove_all(root);
    std::filesystem::remove_all(shim_dir);
    std::filesystem::remove_all(hbin);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_R4_RECORD");

    // The fake vcpkg: records argv, enforces the binary-cache contract the
    // real one enforces, and fabricates the triplet tree the wire NAMES
    // (the scan law: a triplet dir holds include/ or lib/) — but a
    // --dry-run fabricates NOTHING, exactly like the real one (install's
    // preflight runs a dry-run; a shim that installs on it is a lie).
    // The record cannot lie — the wire is proven by execution, not text.
    std::filesystem::create_directories(shim_dir);
    write_file(shim_dir + "/vcpkg", R"SHIM(#!/bin/sh
rec="${VCPM_R4_RECORD:?VCPM_R4_RECORD must be set by the caller}"
printf '%s\n' "$@" >> "$rec"
if [ -n "${VCPKG_DEFAULT_BINARY_CACHE:-}" ] && [ ! -d "$VCPKG_DEFAULT_BINARY_CACHE" ]; then
  echo "error: VCPKG_DEFAULT_BINARY_CACHE must be a directory" >&2
  exit 1
fi
dry=0
t="x64-linux"
for a in "$@"; do
  case "$a" in
    --dry-run) dry=1;;
    --triplet=*) t="${a#--triplet=}";;
  esac
done
[ "$dry" = 1 ] && exit 0
mkdir -p "$PWD/vcpkg_installed/$t/include" "$PWD/vcpkg_installed/$t/lib"
)SHIM");
    const auto chm = run("chmod 755 '" + shim_dir + "/vcpkg'");
    CHECK_EQ(chm.code, 0);

    // Hermetic PATH: the shim shadows the real vcpkg; the fake compilers
    // satisfy the promise probe (a name is a promise, PATH is the judge —
    // install never EXECUTES them, it only proves they exist).
    std::filesystem::create_directories(hbin);
    for (const std::string name : {"fake-r4-g++", "fake-r4-ar",
                                   "x86_64-w64-mingw32-gcc",
                                   "x86_64-w64-mingw32-g++",
                                   "x86_64-w64-mingw32-ar"}) {
        std::string real = "ar";
        if (name.find("g++") != std::string::npos)
            real = "g++";
        else if (name.find("gcc") != std::string::npos)
            real = "gcc";
        write_file(hbin + "/" + name,
                   std::string("#!/bin/sh\nexec ") + real + " \"$@\"\n");
    }
    const auto chmod_all = run("chmod 755 '" + hbin + "'/*");
    CHECK_EQ(chmod_all.code, 0);

    const char* saved_path = getenv("PATH");
    const std::string saved = saved_path ? saved_path : "";
    setenv("PATH", (shim_dir + ":" + hbin + ":" + saved).c_str(), 1);
    setenv("VCPM_R4_RECORD", rec.c_str(), 1);

    write_file(root + "/vcpm.json", R"JSON({
  "name": "tripletwire",
  "std": "c++20",
  "deps": { "fakelib": "*" }
})JSON");
    write_file(root + "/vcpm-nodeps.json",
               "{\n  \"name\": \"tripletwire-nodeps\"\n}\n");

    const std::string tc = root + "/toolchain-r4.json";
    write_file(tc, R"JSON({
  "triple": "r4-cross",
  "os": "linux",
  "arch": "x86_64",
  "cxx": "fake-r4-g++",
  "ar": "fake-r4-ar",
  "vcpkg_triplet": "x-fake-r4"
})JSON");

    const auto rec_text = [&]() {
        return std::filesystem::exists(rec) ? read_file(rec) : std::string();
    };
    const auto do_install = [&](const std::string& tail) {
        return run("cd '" + root + "' && '" + g_vcpm + "' install " + tail);
    };

    // 1. install accepts the axis; 2. the wire names the triplet; 3. the
    //    fabricated tree proves it end-to-end (the scan law rides along).
    std::filesystem::remove(rec);
    const auto i1 = do_install("--target '" + tc + "'");
    CHECK_MSG(i1.code == 0, "install --target exits 0 — got: " + trim(i1.out));
    CHECK_MSG(contains(rec_text(), "--triplet=x-fake-r4"),
              "the vcpkg wire carries --triplet=<profile's vcpkg_triplet>");
    CHECK_MSG(std::filesystem::exists(
                  root + "/.dependencies/vcpkg_installed/x-fake-r4/include"),
              "the fabricated triplet tree matches the wire");
    CHECK_MSG(contains(trim(i1.out), "triplet x-fake-r4"),
              "install announces the discovered triplet — got: " + trim(i1.out));

    // 4. the env form reaches install through the same resolver.
    // Fixture hygiene from here on: each discovery claim installs ALONE —
    // the scan law counts exactly one triplet, and nothing erases siblings.
    std::filesystem::remove_all(root + "/.dependencies");
    std::filesystem::remove(rec);
    const auto i4 = run("cd '" + root + "' && VCPM_TARGET='" + tc + "' '" +
                        g_vcpm + "' install");
    CHECK_MSG(i4.code == 0 && contains(rec_text(), "--triplet=x-fake-r4"),
              "VCPM_TARGET reaches install's wire — got: " + trim(i4.out));

    // 5. NATIVE CHARACTERIZATION: no axis -> the wire is unchanged (no
    //    --triplet; vcpkg's own default decides, vcpm discovers exactly one).
    std::filesystem::remove_all(root + "/.dependencies");
    std::filesystem::remove(rec);
    const auto i5 = do_install("");
    CHECK_MSG(i5.code == 0, "native install exits 0 — got: " + trim(i5.out));
    CHECK_MSG(!contains(rec_text(), "--triplet"),
              "native wire carries no --triplet (vcpkg decides)");

    // 6. an axis whose profile does NOT declare vcpkg_triplet: the wire
    //    stays silent — vcpkg's default decides ("" = not declared).
    const std::string tc_silent = root + "/toolchain-silent.json";
    write_file(tc_silent, R"JSON({
  "triple": "r4-silent",
  "cxx": "fake-r4-g++"
})JSON");
    std::filesystem::remove_all(root + "/.dependencies");
    std::filesystem::remove(rec);
    const auto i6 = do_install("--target '" + tc_silent + "'");
    CHECK_MSG(i6.code == 0 && !contains(rec_text(), "--triplet"),
              "undeclared vcpkg_triplet leaves the wire to vcpkg — got: " +
                  trim(i6.out));

    // 7. THE BYPASS LAW: "none" refuses vcpkg-channel deps by name — a
    //    contract death naming the field, before any artifact is written.
    const std::string tc_none = root + "/toolchain-none.json";
    write_file(tc_none, R"JSON({
  "triple": "r4-none",
  "cxx": "fake-r4-g++",
  "vcpkg_triplet": "none"
})JSON");
    std::filesystem::remove(rec);
    const auto i7 = do_install("--target '" + tc_none + "'");
    CHECK_EQ(i7.code, 1);
    CHECK_MSG(contains(i7.out, "none"),
              "bypass refusal names the bypass — got: " + trim(i7.out));
    CHECK_MSG(contains(i7.out, "vcpkg_triplet"),
              "bypass refusal names the schema field — got: " + trim(i7.out));
    CHECK_MSG(!std::filesystem::exists(rec),
              "bypass refusal never invokes vcpkg");

    // 8. "none" + NO vcpkg-channel deps: clean install, vcpkg never runs.
    std::filesystem::remove(rec);
    const auto i8 = run("cd '" + root + "' && '" + g_vcpm +
                        "' install --target '" + tc_none + "' '" +
                        root + "/vcpm-nodeps.json'");
    CHECK_MSG(i8.code == 0,
              "none + zero deps installs — got: " + trim(i8.out));
    CHECK_MSG(!std::filesystem::exists(rec),
              "none bypass never invokes vcpkg (nothing to install)");

    // 9. THE SHAPE LAW EXTENDS: vcpkg_triplet names a directory under
    //    vcpkg_installed/ — single path component, no escapes.
    {
        const std::string bad = root + "/toolchain-slash.json";
        write_file(bad, R"JSON({
  "triple": "r4-shape",
  "cxx": "fake-r4-g++",
  "vcpkg_triplet": "a/b"
})JSON");
        const auto r = do_install("--target '" + bad + "'");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, "a/b"),
                  "slash vcpkg_triplet dies naming it — got: " + trim(r.out));
    }
    {
        const std::string bad = root + "/toolchain-dotdot.json";
        write_file(bad, R"JSON({
  "triple": "r4-shape",
  "cxx": "fake-r4-g++",
  "vcpkg_triplet": ".."
})JSON");
        const auto r = do_install("--target '" + bad + "'");
        CHECK_EQ(r.code, 1);
        CHECK_MSG(contains(r.out, ".."),
                  "dot-dot vcpkg_triplet dies naming it — got: " + trim(r.out));
    }

    // 10. BUILTIN SYNTHESIS RIDES THE WIRE: --target x86_64-w64-mingw32
    //     resolves the table's profile — its synthesized vcpkg_triplet
    //     (x64-mingw-static) is what the wire carries.
    std::filesystem::remove_all(root + "/.dependencies");
    std::filesystem::remove(rec);
    const auto i10 = do_install("--target x86_64-w64-mingw32");
    CHECK_MSG(i10.code == 0,
              "builtin-triple install exits 0 — got: " + trim(i10.out));
    CHECK_MSG(contains(rec_text(), "--triplet=x64-mingw-static"),
              "builtin synthesis rides the wire");

    // restore the world
    if (saved_path)
        setenv("PATH", saved.c_str(), 1);
    else
        unsetenv("PATH");
    unsetenv("VCPM_R4_RECORD");
    std::filesystem::remove_all(shim_dir);
    std::filesystem::remove_all(hbin);
}

// ---------------------------------------------------------------------------
// 10. THE EMULATOR LAW + THE SKIP LAW — vcpm test's pattern path
//     is the only place vcpm LAUNCHES target artifacts. Under the axis the
//     profile's word is the law: a declared emulator routes every matched
//     binary through it; a cross triple with no emulator reports the skip
//     cleanly. The pattern path's axis strip rides along (--target used to
//     die there as "no test binaries match '--target'").
// ---------------------------------------------------------------------------

static void test_emulator_laws() {
    const std::string root = "/tmp/vcpm-v14-r5";
    const std::string bin_dir = "/tmp/vcpm-v14-r5-bin";
    const std::string rec = root + "/emul-record";
    std::filesystem::remove_all(root);
    std::filesystem::remove_all(bin_dir);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_R5_RECORD");

    // The host's own words (the established law) — the triple a NATIVE
    // build carries. The native-under-axis profile declares EXACTLY this;
    // the profile's word is compared against it, string for string.
    const auto host_probe = run("g++ -dumpmachine");
    CHECK_EQ(host_probe.code, 0);
    const std::string host_triple = trim(host_probe.out);
    CHECK_MSG(!host_triple.empty(),
              "the host compiler answers -dumpmachine — got: " + trim(host_probe.out));

    // Hermetic PATH: the fake compilers and the fake emulator. No vcpkg
    // anywhere near this section — zero deps, zero registries.
    std::filesystem::create_directories(bin_dir);
    write_file(bin_dir + "/fake-r5-g++", "#!/bin/sh\nexec g++ \"$@\"\n");
    write_file(bin_dir + "/fake-r5-emul", R"SHIM(#!/bin/sh
rec="${VCPM_R5_RECORD:?VCPM_R5_RECORD must be set by the caller}"
printf '%s\n' "$@" >> "$rec"
while [ $# -gt 1 ]; do shift; done
exec "$@"
)SHIM");
    const auto chmod_all = run("chmod 755 '" + bin_dir + "'/*");
    CHECK_EQ(chmod_all.code, 0);

    const char* saved_path = getenv("PATH");
    const std::string saved = saved_path ? saved_path : "";
    setenv("PATH", (bin_dir + ":" + saved).c_str(), 1);
    setenv("VCPM_R5_RECORD", rec.c_str(), 1);

    write_file(root + "/vcpm.json", R"JSON({
  "name": "emulaws",
  "std": "c++20",
  "targets": {
    "t_ok":  { "type": "test", "src": ["t_ok.cpp"] },
    "t_bad": { "type": "test", "src": ["t_bad.cpp"] }
  }
})JSON");
    write_file(root + "/t_ok.cpp",
               "#include <cstdio>\nint main() { std::puts(\"r5-marker\"); return 0; }\n");
    write_file(root + "/t_bad.cpp", "int main() { return 3; }\n");

    const std::string tc_cross = root + "/toolchain-cross.json";
    write_file(tc_cross, R"JSON({
  "triple": "r5-cross",
  "cxx": "fake-r5-g++"
})JSON");
    const std::string tc_emul = root + "/toolchain-emul.json";
    write_file(tc_emul, R"JSON({
  "triple": "r5-cross",
  "cxx": "fake-r5-g++",
  "emulator": "fake-r5-emul --sysroot=/r5"
})JSON");
    const std::string tc_native = root + "/toolchain-native.json";
    write_file(tc_native, "{\n  \"triple\": \"" + host_triple +
                              "\",\n  \"cxx\": \"fake-r5-g++\"\n}\n");
    const std::string tc_native_emul = root + "/toolchain-native-emul.json";
    write_file(tc_native_emul, "{\n  \"triple\": \"" + host_triple +
                                   "\",\n  \"cxx\": \"fake-r5-g++\",\n"
                                   "  \"emulator\": \"fake-r5-emul --sysroot=/r5\"\n}\n");

    const auto do_test = [&](const std::string& tail) {
        return run("cd '" + root + "' && '" + g_vcpm + "' test " + tail);
    };
    const auto rec_text = [&]() {
        return std::filesystem::exists(rec) ? read_file(rec) : std::string();
    };

    // 1. THE SKIP LAW: cross + no emulator -> reported cleanly, exit 0.
    //    The build STILL happened (the product exists) — only execution is
    //    skipped; a cross binary does not run on the host.
    std::filesystem::remove(rec);
    const auto s1 = do_test("--target '" + tc_cross + "' t_ok");
    CHECK_MSG(s1.code == 0,
              "cross test without emulator exits cleanly — got: " + trim(s1.out));
    CHECK_MSG(contains(s1.out, "[SKIPPED: cross-target without emulator]"),
              "the skip is reported verbatim — got: " + trim(s1.out));
    CHECK_MSG(std::filesystem::exists(root + "/.build/r5-cross/bin/t_ok"),
              "the cross build happened before the skip");

    // 2. THE EMULATOR LAW: declared -> every matched binary rides through
    //    it; the emulator string is shell, so its arguments are separate
    //    argv words (the record is the proof); the binary really runs.
    std::filesystem::remove(rec);
    const auto s2 = do_test("--target '" + tc_emul + "' t_ok");
    CHECK_MSG(s2.code == 0, "emulator-routed test exits 0 — got: " + trim(s2.out));
    CHECK_MSG(contains(s2.out, "r5-marker"),
              "the binary ran THROUGH the emulator — got: " + trim(s2.out));
    CHECK_MSG(contains(rec_text(), "--sysroot=/r5"),
              "the emulator's arguments ride as argv words");
    CHECK_MSG(contains(rec_text(), "bin/t_ok"),
              "the test binary path reached the emulator");

    // 3. EXIT-CODE HONESTY rides through the emulator: a failing binary
    //    fails the verb (the law, unchanged by the launch prefix).
    std::filesystem::remove(rec);
    const auto s3 = do_test("--target '" + tc_emul + "' t_bad");
    CHECK_EQ(s3.code, 1);
    CHECK_MSG(contains(s3.out, "1 of 1 test binaries failed"),
              "the failure tally flows through the emulator — got: " +
                  trim(s3.out));

    // 4. NATIVE UNDER THE AXIS: profile triple == the host's own words ->
    //    direct execution. The axis alone never skips.
    std::filesystem::remove(rec);
    const auto s4 = do_test("--target '" + tc_native + "' t_ok");
    CHECK_MSG(s4.code == 0 && contains(s4.out, "r5-marker"),
              "native-under-axis test runs direct — got: " + trim(s4.out));
    CHECK_MSG(!contains(s4.out, "[SKIPPED"),
              "the native case never reports the skip");

    // 5. CHARACTERIZATION: no axis -> unchanged (the law: .build/).
    std::filesystem::remove(rec);
    const auto s5 = do_test("t_ok");
    CHECK_MSG(s5.code == 0 && contains(s5.out, "r5-marker"),
              "native test runs direct — got: " + trim(s5.out));
    CHECK_MSG(std::filesystem::exists(root + "/.build/bin/t_ok"),
              "the native layout is untouched by the axis laws");

    // 6. THE PROFILE'S WORD IS THE LAW: an emulator declared on a NATIVE
    //    profile still routes (the law does not depend on crossness).
    std::filesystem::remove(rec);
    const auto s6 = do_test("--target '" + tc_native_emul + "' t_ok");
    CHECK_MSG(s6.code == 0 && contains(rec_text(), "--sysroot=/r5"),
              "a declared emulator routes even on a native triple — got: " +
                  trim(s6.out));

    // restore the world
    if (saved_path)
        setenv("PATH", saved.c_str(), 1);
    else
        unsetenv("PATH");
    unsetenv("VCPM_R5_RECORD");
    std::filesystem::remove_all(bin_dir);
}

// ---------------------------------------------------------------------------
// 11. THE DEPS MERGE CHANNEL — a target "when" block's "deps" fold
//     into the project's external dep set when the predicate matches the
//     target platform identity. FIRST-WINS (merge_path_deps's law), vcpkg-
//     channel form. Install must SEE the merged dep (the generated wire names
//     it); a non-matching block's deps never enter; the build resolves the
//     merged dep through real pkg-config. The fabrication is the oracle.
// ---------------------------------------------------------------------------

static void test_when_dep_merge() {
    const std::string root = "/tmp/vcpm-v14-r6";
    const std::string shim_dir = "/tmp/vcpm-v14-r6-shim";
    const std::string rec = root + "/vcpkg-record";
    std::filesystem::remove_all(root);
    std::filesystem::remove_all(shim_dir);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_R6_RECORD");

    // The fake vcpkg: records argv, enforces the binary-cache contract the
    // real one enforces, and fabricates a REAL triplet tree (fakelib.h,
    // fakelib.pc, libfakelib.a) so the post-install build links honestly
    // through real pkg-config — the oracle, replicated. A --dry-run
    // fabricates NOTHING (install's preflight runs a dry-run; a shim that
    // installs on it is a lie). The record cannot lie.
    std::filesystem::create_directories(shim_dir);
    write_file(shim_dir + "/vcpkg", R"SHIM(#!/bin/sh
rec="${VCPM_R6_RECORD:?VCPM_R6_RECORD must be set by the caller}"
mkdir -p "$rec"
printf '%s\n' "$@" >> "$rec/argv"
if [ -n "${VCPKG_DEFAULT_BINARY_CACHE:-}" ] && [ ! -d "$VCPKG_DEFAULT_BINARY_CACHE" ]; then
  echo "error: VCPKG_DEFAULT_BINARY_CACHE must be a directory" >&2
  exit 1
fi
dry=0
t="x64-linux"
for a in "$@"; do
  case "$a" in
    --dry-run) dry=1;;
    --triplet=*) t="${a#--triplet=}";;
  esac
done
[ "$dry" = 1 ] && exit 0
root="$PWD/vcpkg_installed/$t"
mkdir -p "$root/include" "$root/lib/pkgconfig"
printf '#pragma once\nint fakelib_double(int);\n' > "$root/include/fakelib.h"
printf 'prefix=%s\nName: fakelib\nDescription: fake dependency for vcpm\nVersion: 1.0.0\nCflags: -I${prefix}/include\nLibs: -L${prefix}/lib -lfakelib\n' "$root" > "$root/lib/pkgconfig/fakelib.pc"
src="$(mktemp)"; obj="$(mktemp)"
printf '#include "fakelib.h"\nint fakelib_double(int x) { return x * 2; }\n' > "$src"
g++ -x c++ -c "$src" -I"$root/include" -o "$obj"
ar rcs "$root/lib/libfakelib.a" "$obj"
rm -f "$src" "$obj"
mkdir -p "$PWD/vcpkg_installed/vcpkg"
printf '{}\n' > "$PWD/vcpkg_installed/vcpkg/manifest-info.json"
printf 'pending\n' > "$PWD/vcpkg_installed/vcpkg/status"
exit 0
)SHIM");
    const auto chm = run("chmod 755 '" + shim_dir + "/vcpkg'");
    CHECK_EQ(chm.code, 0);

    // Hermetic PATH: the shim shadows the real vcpkg. The host's g++/ar stay
    // reachable (prepended, not replaced) — the shim's fabrication and the
    // post-install build both ride the real compiler.
    const char* saved_path = getenv("PATH");
    const std::string saved = saved_path ? saved_path : "";
    setenv("PATH", (shim_dir + ":" + saved).c_str(), 1);
    setenv("VCPM_R6_RECORD", rec.c_str(), 1);

    // The matching block rides the HOST's own os word (uname's own answer
    // — vcpm's predicate axis); "linux" hardcoded folds NOTHING on a Mac.
    write_file(root + "/vcpm.json",
               std::string(R"JSON({
  "name": "when-deps",
  "std": "c++20",
  "targets": {
    "app": {
      "type": "app",
      "src": ["app.cpp"],
      "when": [
        { "os": [")JSON") + harness::host_os_word() +
               R"JSON("],   "deps": { "fakelib": "*" } },
        { "os": ["windows"], "deps": { "winonly": "*" } }
      ]
    }
  }
})JSON");
    // The app USES fakelib: a build that links proves the merged dep was
    // resolved through real pkg-config. No top-level deps — the ONLY source
    // of fakelib is the matching when block.
    write_file(root + "/app.cpp",
               "#include \"fakelib.h\"\nint main() { return fakelib_double(21); }\n");

    const auto do_install = [&](const std::string& tail) {
        return run("cd '" + root + "' && '" + g_vcpm + "' install " + tail);
    };
    const auto gen_vcpkg = [&]() {
        return std::filesystem::exists(root + "/.dependencies/vcpkg.json")
                   ? read_file(root + "/.dependencies/vcpkg.json")
                   : std::string();
    };

    // 1. THE MERGE: a matching when block's deps fold into the external dep
    //    set; the install wire NAMES fakelib (bare — "*" normalizes away).
    std::filesystem::remove_all(root + "/.dependencies");
    std::filesystem::remove_all(rec);
    const auto i1 = do_install("");
    CHECK_MSG(i1.code == 0, "install exits 0 — got: " + trim(i1.out));
    CHECK_MSG(contains(gen_vcpkg(), "fakelib"),
              "the matching when block's dep rides the install wire — got: " +
                  trim(gen_vcpkg()));

    // 2. THE FILTER: a NON-matching when block's deps never enter.
    CHECK_MSG(!contains(gen_vcpkg(), "winonly"),
              "the non-matching when block's dep stays out — got: " +
                  trim(gen_vcpkg()));

    // 3. END-TO-END: the app uses fakelib; the build resolves it through
    //    real pkg-config and links — the merged dep is a citizen. (Before
    //    the merge channel exists, fakelib.h is nowhere on the include path
    //    and the build dies: failing for the right reason.)
    const auto b3 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b3.code == 0,
              "the build links the merged dep — got: " + trim(b3.out));

    // 4. THE AXIS IDENTITY DRIVES THE WIRE TOO: a profile declaring os
    //    "windows" makes the WINDOWS block the matching one — winonly rides
    //    the wire, fakelib does not. The identity mechanism is shared with
    //    the build's src/defines merge (pinned elsewhere); this pins the
    //    INSTALL side: cmd_install folds the same blocks against the same
    //    identity function (current_platform_identity).
    write_file(root + "/toolchain-win.json", R"JSON({
  "triple": "x86_64-w64-mingw32",
  "os": "windows",
  "arch": "x86_64",
  "cxx": "g++",
  "ar": "ar"
})JSON");
    std::filesystem::remove_all(root + "/.dependencies");
    std::filesystem::remove_all(rec);
    const auto i4 = run("cd '" + root + "' && '" + g_vcpm +
                        "' install --target '" + root +
                        "/toolchain-win.json'");
    CHECK_MSG(i4.code == 0, "axis install exits 0 — got: " + trim(i4.out));
    CHECK_MSG(contains(gen_vcpkg(), "winonly") &&
                  !contains(gen_vcpkg(), "fakelib"),
              "the profile's os picks the matching block on the wire — got: " +
                  trim(gen_vcpkg()));

    // restore the world
    if (saved_path)
        setenv("PATH", saved.c_str(), 1);
    else
        unsetenv("PATH");
    unsetenv("VCPM_R6_RECORD");
    std::filesystem::remove_all(shim_dir);
}

// Section 12: the systemLibs merge channel.
static void test_when_syslibs_merge() {
    const std::string root = "/tmp/vcpm-v14-r7";
    const std::string fakelib_dir = root + "/fake-lib";
    std::filesystem::remove_all(root);
    unsetenv("VCPM_TARGET");

    // Fabricate a REAL static archive (C linkage: the symbol
    // fakelib_answer) — the oracle's little sibling. LIBRARY_PATH is
    // gcc's OWN -l search path (probed): the fabricated dir rides the
    // ENVIRONMENT, not the manifest — the manifest's only claim is the
    // systemLibs merge. Without the merge, -lfakelib does not exist and
    // LIBRARY_PATH alone cannot fix an undefined reference: the oracle
    // discriminates.
    std::filesystem::create_directories(fakelib_dir);
    write_file(root + "/fake.c", "int fakelib_answer(void) { return 42; }\n");
    const auto fab =
        run("gcc -x c -O0 -c '" + root + "/fake.c' -o '" + fakelib_dir +
            "/fake.o' && ar rcs '" + fakelib_dir + "/libfakelib.a' '" +
            fakelib_dir + "/fake.o' && rm -f '" + fakelib_dir + "/fake.o'");
    CHECK_EQ(fab.code, 0);

    // The matching block rides the HOST's own os word (uname's own answer
    // — vcpm's predicate axis); a hardcoded "linux" folds NOTHING on a Mac.
    write_file(root + "/vcpm.json",
               std::string(R"JSON({
  "name": "when-syslibs",
  "std": "c++20",
  "targets": {
    "sysapp": {
      "type": "app",
      "src": ["app.cpp"],
      "when": [
        { "os": [")JSON") + harness::host_os_word() +
               R"JSON("],   "systemLibs": ["fakelib"] },
        { "os": ["windows"], "systemLibs": ["winonly"] }
      ]
    }
  }
})JSON");
    // The app CALLS the fabricated symbol: the build links iff the merged
    // systemLibs became real -l flags. No other source of fakelib_answer.
    write_file(root + "/app.cpp",
               "extern \"C\" int fakelib_answer(void);\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", fakelib_answer()); return 0; }\n");

    // 1. THE MERGE: native host — the matching block's systemLibs fold into
    //    the target; -lfakelib rides the link edge and the link resolves
    //    through the fabricated archive.
    setenv("LIBRARY_PATH", fakelib_dir.c_str(), 1);
    const auto b1 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b1.code == 0,
              "the build links the merged system lib — got: " + trim(b1.out));
    const std::string ninja1 = read_file(root + "/.build/build.ninja");
    CHECK_MSG(contains(ninja1, "-lfakelib") && !contains(ninja1, "winonly"),
              "the link edge names -lfakelib and never winonly — got: " +
                  trim(ninja1));

    // 2. THE BEHAVIOR: the binary RUNS — 42 from the fabricated archive.
    const auto r2 = run("'" + root + "/.build/bin/sysapp'");
    CHECK_MSG(r2.code == 0 && contains(r2.out, "42"),
              "the merged system lib's symbol runs — got: " + trim(r2.out));

    // 3. THE FILTER UNDER THE AXIS: a profile declaring os "windows" makes
    //    the WINDOWS block the matching one — -lwinonly rides the link edge,
    //    -lfakelib does not. The build dies "cannot find -lwinonly": the
    //    death names the flag, proving it rode the real link command line.
    write_file(root + "/toolchain-win.json", R"JSON({
  "triple": "x86_64-w64-mingw32",
  "os": "windows",
  "arch": "x86_64",
  "cxx": "g++",
  "ar": "ar"
})JSON");
    const auto b3 = run("cd '" + root + "' && '" + g_vcpm +
                        "' build --target '" + root + "/toolchain-win.json'");
    CHECK_MSG(b3.code != 0 && contains(b3.out, "winonly"),
              "the axis build dies naming winonly — got: " + trim(b3.out));
    const std::string ninja3 =
        read_file(root + "/.build/x86_64-w64-mingw32/build.ninja");
    CHECK_MSG(contains(ninja3, "-lwinonly") && !contains(ninja3, "-lfakelib"),
              "the profile's os swaps the link edge's system libs — got: " +
                  trim(ninja3));

    // restore the world
    unsetenv("LIBRARY_PATH");
    std::filesystem::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom, test_install.cpp:559).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_parse_laws();
    test_merge_laws();
    test_target_laws();
    test_cross_layout_laws();
    test_triplet_wire();
    test_emulator_laws();
    test_when_dep_merge();
    test_when_syslibs_merge();
    return harness::summary("test_cross");
}