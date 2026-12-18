// tests/test_v22_env.cpp — V22-R1: THE ENV-EXPANSION LAW.
//
// The Commander's ruling (2026-12-15, verbatim spirit): installing the SDK
// is the USER's job; the vcpm.json maintainer READS the environment
// variable ($VITASDK) and passes it along to whoever needs it — naturally
// WITHOUT polluting the PATH. The sdks locator already carries the law in
// its own shape (V15-R3: ordered `env` names — the FIRST set defines the
// SDK root). The toolchain PROFILE is the other site: its cc/cxx/ar/
// sysroot/emulator strings and its cflags/ldflags arrays carry "$VAR" /
// "${VAR}" references that expand against the environment AT PARSE TIME.
// Unset variable = honest death naming it; a "$" with no name behind it is
// a literal; single pass — no recursive expansion (ledgered).
//
// The compiler path is PROBED at test setup (command -v g++ — the box's
// own words, never a hardcoded path). The magic numbers are evidence.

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

// The box's own compiler, probed — never hardcoded.
static std::string probe_cxx() {
    FILE* p = popen("command -v g++ 2>/dev/null", "r");
    if (!p) return "";
    char buf[4096];
    std::string out;
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return trim(out);
}

struct fixture {
    std::string tmp;
    std::string root;
    std::string profile;
};

static fixture make_fixture(const std::string& profile_json) {
    fixture f;
    char buf[] = "/tmp/vcpm-v22env-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";
    f.profile = f.tmp + "/toolchain.json";
    write_file(f.profile, profile_json);
    write_file(f.root + "/vcpm.json", R"JSON({
  "name": "rootproj",
  "std": "c++20",
  "targets": {"main_app": {"type": "app", "src": ["src/main.cpp"]}},
  "deps": {}
})JSON");
    write_file(f.root + "/src/main.cpp",
               "#include <cstdio>\n"
               "int main() { std::printf(\"env-ok\\n\"); return 0; }\n");
    return f;
}

// ---------------------------------------------------------------------------
// 1. THE HAPPY PATH — cc/cxx carry "$VCPM_TEST_CXX": the profile resolves,
//    the build compiles with the EXPANDED compiler, the binary runs.
// ---------------------------------------------------------------------------

static void test_expansion_happy_path() {
    const fixture f = make_fixture(R"JSON({
  "triple": "x86_64-linux",
  "cc": "$VCPM_TEST_CXX",
  "cxx": "$VCPM_TEST_CXX",
  "ar": "ar"
})JSON");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" +
                       f.profile + "'");
    CHECK_MSG(b.code == 0,
              "the $VAR-expanded profile resolves and builds — got: " +
                  trim(b.out));
    const auto r = run("'" + f.root + "/.build/x86_64-linux/bin/main_app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "env-ok"),
              "the expanded toolchain produced a running binary — got: " +
                  trim(r.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE UNSET DEATH — cc carries "$VCPM_TEST_NOPE" (never set): the parse
//    dies honestly, NAMING the variable. No phantom compiler, no mystery.
// ---------------------------------------------------------------------------

static void test_unset_variable_dies() {
    const fixture f = make_fixture(R"JSON({
  "triple": "x86_64-linux",
  "cc": "$VCPM_TEST_NOPE",
  "cxx": "$VCPM_TEST_CXX",
  "ar": "ar"
})JSON");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_TEST_NOPE");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" +
                       f.profile + "'");
    CHECK_MSG(b.code != 0 && contains(b.out, "VCPM_TEST_NOPE"),
              "the unset variable dies by name — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. THE BRACED FORM — "${VCPM_TEST_CXX}" expands the same.
// ---------------------------------------------------------------------------

static void test_braced_form() {
    const fixture f = make_fixture(R"JSON({
  "triple": "x86_64-linux",
  "cc": "${VCPM_TEST_CXX}",
  "cxx": "${VCPM_TEST_CXX}",
  "ar": "ar"
})JSON");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" +
                       f.profile + "'");
    CHECK_MSG(b.code == 0,
              "the ${VAR} form expands the same — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 4. THE ARRAY CHANNEL — cflags entries expand too: "-DENVFLAG=$VCPM_TEST_
//    FLAG" rides the compile edges with the expanded value.
// ---------------------------------------------------------------------------

static void test_array_channel() {
    const fixture f = make_fixture(R"JSON({
  "triple": "x86_64-linux",
  "cc": "$VCPM_TEST_CXX",
  "cxx": "$VCPM_TEST_CXX",
  "ar": "ar",
  "cflags": ["-DENVFLAG=$VCPM_TEST_FLAG"]
})JSON");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" +
                       f.profile + "'");
    CHECK_MSG(b.code == 0,
              "the cflags array expands and builds — got: " + trim(b.out));
    const std::string ninja =
        read_file(f.root + "/.build/x86_64-linux/build.ninja");
    CHECK_MSG(contains(ninja, "-DENVFLAG=1"),
              "the expanded flag rides the edges — got: " + ninja);

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 5. THE LITERAL DOLLAR — a "$" with no name behind it is a LITERAL, never
//    a death: "-DLITERAL=100$" rides verbatim.
// ---------------------------------------------------------------------------

static void test_literal_dollar() {
    const fixture f = make_fixture(R"JSON({
  "triple": "x86_64-linux",
  "cc": "$VCPM_TEST_CXX",
  "cxx": "$VCPM_TEST_CXX",
  "ar": "ar",
  "cflags": ["-DLITERAL=100$"]
})JSON");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" +
                       f.profile + "'");
    CHECK_MSG(b.code == 0,
              "the literal $ rides — got: " + trim(b.out));
    const std::string ninja =
        read_file(f.root + "/.build/x86_64-linux/build.ninja");
    CHECK_MSG(contains(ninja, "-DLITERAL=100$"),
              "the literal $ rides verbatim — got: " + ninja);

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
    const std::string cxx = probe_cxx();
    if (cxx.empty()) {
        std::fprintf(stderr, "no g++ on PATH — the suite cannot probe\n");
        return harness::summary("test_v22_env");
    }
    setenv("VCPM_TEST_CXX", cxx.c_str(), 1);
    setenv("VCPM_TEST_FLAG", "1", 1);
    test_expansion_happy_path();
    test_unset_variable_dies();
    test_braced_form();
    test_array_channel();
    test_literal_dollar();
    return harness::summary("test_v22_env");
}