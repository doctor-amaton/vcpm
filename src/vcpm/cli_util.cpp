// src/vcpm/cli_util.cpp — the CLI's shared input helpers.
#include "vcpm/cli_util.hpp"

#include "vcpm/cli_state.hpp"
#include "vcpm/ninja.hpp"

#include <sys/wait.h>

#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace vcpm::cli {

int print_diagnostics(const std::string& origin,
                      const std::vector<vcpm::json::error>& errors) {
    for (const auto& e : errors) {
        std::fprintf(stderr, "%s:%zu:%zu: error: %s\n", origin.c_str(), e.line,
                     e.col, e.message.c_str());
    }
    return 1;
}

bool read_lockfile(const std::filesystem::path& root,
                   vcpm::lockfile::model& out) {
    const fs::path lock_path = root / "vcpm.lock";
    std::error_code exists_ec;
    if (!fs::exists(lock_path, exists_ec)) return true;
    std::ifstream in(lock_path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open lockfile\n",
                     lock_path.string().c_str());
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto lr = vcpm::lockfile::parse(ss.str());
    if (!lr.ok) {
        print_diagnostics(lock_path.string(), lr.errors);
        return false;
    }
    out = lr.value;
    return true;
}

std::vector<std::string> scan_triplets(const std::string& dir_s) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::is_directory(dir_s, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir_s, ec)) {
        if (!fs::is_directory(e.path(), ec)) continue;
        const fs::path p = e.path();
        if (fs::is_directory(p / "include", ec) ||
            fs::is_directory(p / "lib", ec))
            out.push_back(p.filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string env_get(const std::string& name) {
    const char* v = std::getenv(name.c_str());
    return v ? std::string(v) : std::string();
}

namespace {

std::string lower_ascii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

bool have_command(const std::string& name) {
    std::string cmd = "command -v " + name + " >/dev/null 2>&1";
    int rc = std::system(cmd.c_str());
    return rc == 0;
}

captured_run capture(const std::string& cmd) {
    std::string full = cmd + " 2>&1";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return {-1, "<popen failed>"};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int status = pclose(p);
    const int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status)
                                                        : -1;
    return {code, out};
}

int capture_cmd(const std::string& cmd, std::string& out) {
    FILE* p = popen((cmd + " 2>&1").c_str(), "r");
    if (!p) return -1;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    return (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : 1;
}

std::string capture_stdout(const std::string& cmd) {
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "<popen failed>";
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

vcpm::ninja::toolchain probe_toolchain(bool& found) {
    found = false;
    // gcc family first, then clang. MSVC arrives with its own probe.
    // The C channel rides cc alongside — if the box has g++ but no gcc
    // (pathological), cc stays empty and rule cc borrows cxx; the probe
    // stays honest, the fallback is documented, never a hope.
    if (have_command("g++")) {
        found = true;
        return {"gcc", have_command("gcc") ? "gcc" : "", "g++", "ar"};
    }
    if (have_command("clang++")) {
        found = true;
        return {"clang", have_command("clang") ? "clang" : "", "clang++",
                "ar"};
    }
    return {};
}

platform_id probe_platform(const vcpm::ninja::toolchain& tc) {
    platform_id p;
    std::string out;
    if (capture_cmd("uname -s", out) == 0) p.os = lower_ascii(trim(out));
    out.clear();
    if (capture_cmd("uname -m", out) == 0) p.arch = trim(out);
    out.clear();
    if (!tc.cxx.empty() && capture_cmd("'" + tc.cxx + "' -dumpmachine", out) == 0)
        p.triple = trim(out);
    return p;
}

platform_id target_platform_identity(const vcpm::ninja::toolchain& tc) {
    platform_id p = probe_platform(tc);
    if (!g_target.os.empty()) p.os = g_target.os;
    if (!g_target.arch.empty()) p.arch = g_target.arch;
    p.triple = g_target.triple;
    return p;
}

platform_id current_platform_identity() {
    bool found = false;
    const auto tc = probe_toolchain(found);
    (void)found; // deliberately unread: best-effort, not a hard death
    return g_target_axis ? target_platform_identity(tc) : probe_platform(tc);
}

} // namespace vcpm::cli