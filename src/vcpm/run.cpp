// src/vcpm/run.cpp — the run organ: the build-and-run engine.
#include "vcpm/run.hpp"

#include <sys/wait.h>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "vcpm/build.hpp"
#include "vcpm/cli_state.hpp"
#include "vcpm/ninja.hpp"
#include "vcpm/resolution.hpp"

namespace vcpm::cli {
namespace {

// {deps_inc}/{deps_lib} script substitution. The tokens expand to the
// RESOLVED dep flags (pkg-config --cflags/--libs, the law) BEFORE sh ever
// sees the script. Order is dep-NAME sorted (the manifest model is a
// std::map — determinism is a law, not insertion order). No deps -> the tokens
// substitute to the empty string (they vanish, they do not linger). Unknown
// {tokens} pass through untouched: vcpm substitutes exactly two tokens, no
// magic. ONE LAW, EVERY ENTRY: every script invocation rides execute()'s
// script branch, so every entry point substitutes identically.
std::string expand_script_tokens(
    const std::string& script,
    const std::map<std::string, vcpm::ninja::external_dep_flags>& ext_deps) {
    if (script.find("{deps_") == std::string::npos) return script;
    std::string inc, lib;
    for (const auto& kv : ext_deps) { // map order: dep-name sorted
        const bool has_c = !kv.second.cflags.empty();
        const bool has_l = !kv.second.libs.empty();
        if (has_c) {
            if (!inc.empty()) inc += " ";
            inc += kv.second.cflags;
        }
        if (has_l) {
            if (!lib.empty()) lib += " ";
            lib += kv.second.libs;
        }
    }
    std::string out = script;
    out = vcpm::ninja::detail::replace_all(out, "{deps_inc}", inc);
    out = vcpm::ninja::detail::replace_all(out, "{deps_lib}", lib);
    return out;
}

} // namespace

int run_script(const std::string& root, const std::string& script,
               bool truncate_logs) {
    const std::string cmd = "cd '" + root + "' && " + script + " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) {
        std::fputs("vcpm: error: cannot run script\n", stderr);
        return 1;
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : 1;

    if (truncate_logs) {
        std::vector<std::string> lines;
        size_t start = 0;
        while (start <= out.size()) {
            size_t nl = out.find('\n', start);
            size_t end = (nl == std::string::npos) ? out.size() : nl;
            if (end > start || nl != std::string::npos)
                lines.push_back(out.substr(start, end - start));
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        // Drop a trailing empty line from the final newline, if present.
        if (!lines.empty() && lines.back().empty()) lines.pop_back();
        if (lines.size() > 40) {
            std::printf("... (truncated: showing last 40 of %zu lines) ...\n",
                        lines.size());
            for (size_t i = lines.size() - 40; i < lines.size(); ++i)
                std::printf("%s\n", lines[i].c_str());
        } else {
            for (const auto& line : lines) std::printf("%s\n", line.c_str());
        }
    } else {
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fflush(stdout);
    }
    return code;
}

int execute(int argc, char** argv, const char* script_name, bool truncate_logs,
            std::vector<std::string>* test_binaries) {
    // The target axis is stripped BEFORE anything interprets argv —
    // execute's argv[0]=manifest convention must never see --target.
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    const std::string manifest = args.empty() ? "vcpm.json" : args[0];
    const auto g = generate_project(manifest);
    if (!g.ok) return 1;
    if (test_binaries) *test_binaries = g.test_outputs;

    const int rc = run_ninja(g.root_s);
    if (rc != 0) return rc;

    // The SONAME ABI check rides AFTER the build (the build is the product;
    // the check is the diagnosis on top). Warnings are reported, never
    // fatal; no readelf (a non-ELF host) skips it honestly (the probe gate).
    check_abi_consistency(g);

    // The lint pass rides AFTER the build (the build is the product;
    // lint is the analysis on top). Warnings are reported, not fatal; an
    // absent clang-tidy dies honestly (the probe gate).
    if (g_lint) {
        const int lint_rc = run_lint_pass(g);
        if (lint_rc != 0) return lint_rc;
    }

    if (script_name) {
        const auto it = g.manifest.scripts.find(script_name);
        if (it == g.manifest.scripts.end()) {
            std::fprintf(stderr,
                         "vcpm: error: manifest declares no \"%s\" script",
                         script_name);
            if (!g.manifest.scripts.empty()) {
                std::fputs(" (declared:", stderr);
                for (const auto& kv : g.manifest.scripts)
                    std::fprintf(stderr, " %s", kv.first.c_str());
            }
            std::fputs("\n", stderr);
            return 1;
        }
        // {deps_inc}/{deps_lib} substitute before sh sees the script.
        return run_script(g.root_s, expand_script_tokens(it->second, g.ext_deps),
                          truncate_logs);
    }
    return 0;
}


}  // namespace vcpm::cli
