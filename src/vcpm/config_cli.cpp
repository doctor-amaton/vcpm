// src/vcpm/config_cli.cpp — the config CLI organ: `vcpm config`.
#include "vcpm/config_cli.hpp"

#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <sstream>
#include <string>

#include "vcpm/cli_util.hpp"
#include "vcpm/config.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/usage.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {
namespace {

// --- config verb ---

std::string stdin_prompt(const vcpm::manifest::config_entry& entry) {
    std::printf("%s: ", entry.prompt.c_str());
    std::fflush(stdout);
    char buf[4096];
    if (!std::fgets(buf, sizeof buf, stdin)) return ""; // EOF = decline
    std::string line = buf;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' ||
                             line.back() == ' ' || line.back() == '\t'))
        line.pop_back();
    return line;
}

} // namespace

int cmd_config(int argc, char** argv) {
    std::string manifest;
    bool check = false;
    bool non_interactive = false;
    for (int i = 0; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--check") {
            check = true;
        } else if (a == "--non-interactive") {
            non_interactive = true;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        } else {
            std::fprintf(stderr, "vcpm: error: unknown argument '%s'\n",
                         std::string(a).c_str());
            usage(stderr);
            return 1;
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);

    if (vr.manifest.config.empty()) {
        std::fputs("vcpm config: no config block declared — nothing to "
                   "resolve\n",
                   stdout);
        return 0;
    }

    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const std::string rc_path = (fs::path(root_s) / ".vcpmrc").string();

    // --check and --non-interactive both force the never-block path:
    // resolve_interactive never prompts under either — CI safety.
    const bool no_prompt = check || non_interactive;
    const bool tty = ::isatty(::fileno(stdin)) != 0;

    const auto r = vcpm::config::resolve_interactive(
            vr.manifest.config, rc_path, env_get, stdin_prompt, tty,
            no_prompt);
    if (!r.ok) {
        // The loader's diagnostics name the key, env var, and .vcpmrc —
        // printed verbatim, never double-prefixed.
        for (const auto& e : r.errors)
            std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());
        return 1;
    }
    for (const auto& v : r.values)
        std::printf("vcpm config: %s = %s (from %s)\n", v.key.c_str(),
                    v.value.c_str(), v.source.c_str());
    return 0;
}

}  // namespace vcpm::cli
