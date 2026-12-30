// tests/test_triplet.cpp — the ${triplet} include-path variable.
//
// THE LAW THIS SUITE PINS: a manifest writes
// .dependencies/installed/${triplet}/include/... and `vcpm build`
// substitutes the one installed triplet directory — the same value the
// libs-form -I synthesis rides. The variable dies at resolution; the
// emitter only ever sees plain paths. Honest death: no triplet (deps not
// installed) or more than one (ambiguous) is named, never guessed. A
// manifest that never writes ${triplet} is untouched (no scan, no noise).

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

// ---------------------------------------------------------------------------
// The fixture: a root whose ONE app carries ${triplet} in its includeDirs.
// The installed triplet dir (when `triplet` is non-empty) gets an include/
// subdir — scan_triplets only counts a dir as a triplet when it carries
// include/ or lib/.
// ---------------------------------------------------------------------------

struct fixture {
    std::string tmp;
    std::string root;
};

static fixture make_fixture(const std::string& triplet) {
    fixture f;
    char buf[] = "/tmp/vcpm-triplet-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";

    write_file(f.root + "/vcpm.json",
               std::string(R"JSON({
  "name": "tripletproj",
  "std": "c++20",
  "targets": {
    "demo": {"type": "app", "src": ["src/main.cpp"],
             "includeDirs": [".dependencies/installed/${triplet}/include/skia"]}
  },
  "deps": {}
})JSON"));
    write_file(f.root + "/src/main.cpp",
               "#include <cstdio>\n"
               "int main() { std::printf(\"hi\\n\"); return 0; }\n");

    if (!triplet.empty())
        fs::create_directories(
            f.root + "/.dependencies/installed/" + triplet + "/include");

    return f;
}

// ---------------------------------------------------------------------------
// 1. THE EXPANSION RIDES — ${triplet} resolves to the installed triplet in
//    build.ninja; the variable itself never reaches the emitter.
// ---------------------------------------------------------------------------

static void test_expansion() {
    const fixture f = make_fixture("test-triplet");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0, "the build succeeds — got: " + trim(b.out));

    const std::string ninja = read_file(f.root + "/.build/build.ninja");
    CHECK_MSG(
        contains(ninja, ".dependencies/installed/test-triplet/include/skia"),
        "the expanded triplet path rides into build.ninja — got: " + ninja);
    CHECK_MSG(!contains(ninja, "${triplet}"),
              "the ${triplet} variable never reaches the emitter — got: " +
                  ninja);

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE NO-TRIPLET DEATH — ${triplet} with nothing installed names the
//    problem (run vcpm install); it never guesses a path.
// ---------------------------------------------------------------------------

static void test_no_triplet_dies() {
    const fixture f = make_fixture(""); // no installed triplet
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code != 0,
              "the build dies without an installed triplet — got: " +
                  trim(b.out));
    CHECK_MSG(contains(b.out, "${triplet}") || contains(b.out, "install"),
              "the death names ${triplet} / the install fix — got: " +
                  trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. THE AMBIGUITY DEATH — two installed triplets name the conflict; the
//    build never picks one silently.
// ---------------------------------------------------------------------------

static void test_ambiguous_dies() {
    const fixture f = make_fixture("triplet-a");
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");
    fs::create_directories(
        f.root + "/.dependencies/installed/triplet-b/include");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code != 0, "the build dies on ambiguity — got: " + trim(b.out));
    CHECK_MSG(contains(b.out, "ambiguous") || contains(b.out, "triplets"),
              "the death names the ambiguity — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 4. THE NO-OP — a manifest that never writes ${triplet} is untouched: no
//    scan, no demand, the build succeeds exactly as before.
// ---------------------------------------------------------------------------

static void test_noop_without_variable() {
    const fixture f = make_fixture(""); // no triplet installed...
    if (f.tmp.empty()) return;
    unsetenv("VCPM_TARGET");
    // ...and a manifest with a PLAIN includeDir (no ${triplet}).
    write_file(f.root + "/vcpm.json",
               std::string(R"JSON({
  "name": "plainproj",
  "std": "c++20",
  "targets": {
    "demo": {"type": "app", "src": ["src/main.cpp"],
             "includeDirs": ["include"]}
  },
  "deps": {}
})JSON"));
    fs::create_directories(f.root + "/include");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the plain manifest builds untouched — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_expansion();
    test_no_triplet_dies();
    test_ambiguous_dies();
    test_noop_without_variable();
    return harness::summary("test_triplet");
}