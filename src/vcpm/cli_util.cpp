// src/vcpm/cli_util.cpp — the CLI's shared input helpers.
#include "vcpm/cli_util.hpp"

#include <algorithm>
#include <cstdio>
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

} // namespace vcpm::cli