// tests/test_v22_cchannel.cpp — V22: THE C CHANNEL.
//
// The PVR_PSP2 dogfood exposed the gap: the driver stack is 100% C (zero
// .cpp — the extension census is the evidence), but vcpm's C++ channel feeds
// EVERY source to tc.cxx, forcing C++ semantics (the void*→unsigned-int
// conversions, the whole C-vs-C++ class). The Commander's ruling
// (2026-12-15): add a C channel — .c sources ride tc.cc (the C compiler),
// .cpp/.cc/.cxx ride tc.cxx. Extension-based compiler selection.
//
// The oracle is the box: a .c file that is VALID C but INVALID C++ (the
// implicit void*→int* conversion) must compile under the C channel. Before
// the channel it dies under g++; after it rides gcc. The compilers are
// PROBED at setup (command -v), never hardcoded. A lib target is the cleanest
// probe — a static archive has NO link step, so the channel is exercised
// purely at compile time.

#include "harness.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

static std::string g_vcpm = "build/vcpm";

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

static std::string probe_tool(const char* tool) {
    std::string cmd = std::string("command -v ") + tool + " 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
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

static fixture make_fixture(const std::string& cc, const std::string& cxx) {
    fixture f;
    char buf[] = "/tmp/vcpm-v22cc-XXXXXX";
    const char* d = mkdtemp(buf);
    if (!d) return f;
    f.tmp = d;
    f.root = f.tmp + "/root";
    f.profile = f.tmp + "/toolchain.json";
    std::string prof = std::string("{\n")
        .append("  \"triple\": \"x86_64-linux\",\n")
        .append("  \"cc\": \"").append(cc).append("\",\n")
        .append("  \"cxx\": \"").append(cxx).append("\",\n")
        .append("  \"ar\": \"ar\"\n}\n");
    write_file(f.profile, prof);
    return f;
}

static void write_manifest(const fixture& f, const std::string& target_json) {
    write_file(f.root + "/vcpm.json",
               "{\n  \"name\": \"cch\",\n  \"std\": \"c++20\",\n  \"targets\": { " +
                   target_json + " }\n}\n");
}

// ---------------------------------------------------------------------------
// 1. THE C CHANNEL — a .c file that is valid C but INVALID C++ (implicit
//    void*→int*) compiles under the C channel. Before the channel it dies
//    under g++; after it rides gcc.
// ---------------------------------------------------------------------------

static void test_c_compiles_as_c() {
    const std::string gcc = probe_tool("gcc");
    const std::string gxx = probe_tool("g++");
    if (gcc.empty() || gxx.empty()) return;
    const fixture f = make_fixture(gcc, gxx);
    if (f.tmp.empty()) return;

    write_manifest(f, R"JSON(
      "cprobe": { "type": "lib", "src": ["probe.c"] }
    )JSON");
    write_file(f.root + "/probe.c",
               "int c_channel_probe(void *p) {\n"
               "    int *q = p; /* C: OK; C++: invalid conversion */\n"
               "    return q != 0;\n"
               "}\n");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" + f.profile + "'");
    CHECK_MSG(b.code == 0,
              "the .c rides the C channel (gcc) and builds — got: " + trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 2. THE C++ CHANNEL IS UNTOUCHED — a .cpp file still rides cxx.
// ---------------------------------------------------------------------------

static void test_cpp_unchanged() {
    const std::string gcc = probe_tool("gcc");
    const std::string gxx = probe_tool("g++");
    if (gcc.empty() || gxx.empty()) return;
    const fixture f = make_fixture(gcc, gxx);
    if (f.tmp.empty()) return;

    write_manifest(f, R"JSON(
      "cppprobe": { "type": "lib", "src": ["probe.cpp"] }
    )JSON");
    write_file(f.root + "/probe.cpp",
               "int cpp_channel_probe() { return 0; }\n");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" + f.profile + "'");
    CHECK_MSG(b.code == 0,
              "the .cpp still rides the C++ channel and builds — got: " +
                  trim(b.out));

    fs::remove_all(f.tmp);
}

// ---------------------------------------------------------------------------
// 3. THE NINJA ROUTING — ONE target with a .c AND a .cpp: the .c edge rides
//    rule cc, the .cpp edge rides rule cxx. The generated file is the proof.
// ---------------------------------------------------------------------------

static void test_ninja_routing() {
    const std::string gcc = probe_tool("gcc");
    const std::string gxx = probe_tool("g++");
    if (gcc.empty() || gxx.empty()) return;
    const fixture f = make_fixture(gcc, gxx);
    if (f.tmp.empty()) return;

    write_manifest(f, R"JSON(
      "mixed": { "type": "lib", "src": ["mix_c.c", "mix_cpp.cpp"] }
    )JSON");
    write_file(f.root + "/mix_c.c", "int mix_c(void) { return 0; }\n");
    write_file(f.root + "/mix_cpp.cpp", "int mix_cpp() { return 0; }\n");

    const auto b = run("cd '" + f.root + "' && '" + g_vcpm + "' build "
                       "--target '" + f.profile + "'");
    CHECK_MSG(b.code == 0, "the mixed target builds — got: " + trim(b.out));
    const std::string ninja =
        read_file(f.root + "/.build/x86_64-linux/build.ninja");
    CHECK_MSG(contains(ninja, "rule cc") && contains(ninja, ": cc "),
              "rule cc exists and a .c edge rides it — got: " + ninja);
    CHECK_MSG(contains(ninja, ": cxx "),
              "the .cpp edge still rides cxx — got: " + ninja);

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
    test_c_compiles_as_c();
    test_cpp_unchanged();
    test_ninja_routing();
    return harness::summary("test_v22_cchannel");
}