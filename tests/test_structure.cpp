// tests/test_structure.cpp — the structural gate.
//
// main.cpp is the CLI's monolith, and the goal is to shrink it as code moves
// out into modules. This suite pins the ratchet: main.cpp must stay at or
// under the line budget, and the budget only ever moves DOWN — when the
// monolith shrinks, the budget is re-pinned to the new actual count,
// tightening the ratchet. Any change that grows the monolith past the budget
// fails here. The 1500-line mark — the fully-modularized-CLI target — is
// behind us; the ratchet keeps tightening.
//
// The second check is manifest hygiene: every literal src entry in
// vcpm.json must exist on disk. A renamed or deleted source that the
// manifest still declares is caught here, not at build time.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "harness.hpp"

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;

// THE RATCHET BUDGET. main.cpp must stay <= this many lines. This number
// only ever decreases: each extraction ratchets it to the new actual.
static constexpr size_t k_main_line_budget = 1133;

static std::string find_repo_root(const char* vcpm_bin) {
    std::error_code ec;
    // Walk up from the test binary's directory first (build/ -> repo root),
    // then from the cwd. An installed binary with no repo around it skips
    // honestly — no phantom checks (the self-host suite's own posture).
    for (fs::path p = fs::path(vcpm_bin).parent_path(); !p.empty();
         p = p.parent_path()) {
        if (fs::exists(p / "src/vcpm/main.cpp", ec)) return p.string();
    }
    for (fs::path p = fs::current_path(ec); !p.empty(); p = p.parent_path()) {
        if (fs::exists(p / "src/vcpm/main.cpp", ec)) return p.string();
    }
    return {};
}

static size_t count_lines(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string s = ss.str();
    return static_cast<size_t>(std::count(s.begin(), s.end(), '\n'));
}

int main(int argc, char** argv) {
    const char* vcpm_bin = argc > 1 ? argv[1] : "./build/vcpm";
    const std::string root = find_repo_root(vcpm_bin);
    if (root.empty()) {
        std::printf("(structure: no repo root found — skipped)\n");
        return harness::summary("test_structure");
    }

    // 1. THE RATCHET: main.cpp stays at or under the budget.
    const fs::path main_cpp = fs::path(root) / "src/vcpm/main.cpp";
    const size_t lines = count_lines(main_cpp);
    CHECK_MSG(lines <= k_main_line_budget,
              "main.cpp is " + std::to_string(lines) +
                  " lines — over the ratchet budget of " +
                  std::to_string(k_main_line_budget) +
                  "; extract code or lower the budget honestly");

    // 2. MANIFEST HYGIENE: every literal src entry exists on disk.
    std::ifstream in(fs::path(root) / "vcpm.json", std::ios::binary);
    CHECK_MSG(static_cast<bool>(in), "the repo's vcpm.json is readable");
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto parsed = nlohmann::json::parse(ss.str(), nullptr, false);
    CHECK_MSG(parsed.is_object(), "the repo's vcpm.json parses");
    if (parsed.is_object() && parsed.contains("targets")) {
        for (const auto& [tname, target] : parsed["targets"].items()) {
            if (!target.contains("src") || !target["src"].is_array())
                continue;
            for (const auto& src : target["src"]) {
                if (!src.is_string()) continue;
                const std::string entry = src.get<std::string>();
                // Globs are patterns, not paths — skip them.
                if (entry.find('*') != std::string::npos) continue;
                CHECK_MSG(fs::exists(fs::path(root) / entry),
                          "vcpm.json target '" + tname + "' declares '" +
                              entry + "', which exists");
            }
        }
    }

    return harness::summary("test_structure");
}