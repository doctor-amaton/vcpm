// src/vcpm/main.cpp — the vcpm CLI.
//
// The CLI owns the origin name in diagnostics; the parser owns totality; the
// emitter owns the ninja text. Link flags come from pkg-config, not filename
// archaeology. Semantics in, flags out.
#include "vcpm/cli_state.hpp"
#include "vcpm/mutators.hpp"
#include "vcpm/export.hpp"
#include "vcpm/package.hpp"
#include "vcpm/init.hpp"
#include "vcpm/install.hpp"
#include "vcpm/run.hpp"
#include "vcpm/test.hpp"
#include "vcpm/doctor.hpp"
#include "vcpm/usage.hpp"
#include "vcpm/config_cli.hpp"
#include "vcpm/compdb_cli.hpp"
#include "vcpm/validate.hpp"
#include "vcpm/sbom_cli.hpp"



#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {


using vcpm::cli::cmd_install;
using vcpm::cli::cmd_uninstall;
using vcpm::cli::cmd_export;
using vcpm::cli::cmd_package;
using vcpm::cli::cmd_init;
using vcpm::cli::execute;
using vcpm::cli::cmd_test;
using vcpm::cli::cmd_colors;
using vcpm::cli::cmd_doctor;
using vcpm::cli::usage;
using vcpm::cli::cmd_config;
using vcpm::cli::cmd_compdb;
using vcpm::cli::cmd_validate;


// The version stamp — the single source of truth every build path compiles
// from. Semver, because `--version` is the first command a user runs.
static constexpr const char* k_version = "0.15.68";

} // namespace

int main(int argc, char** argv) {
    // --system-deps — the distro-mode switch, stripped BEFORE verb
    // dispatch (the target axis's strip-first law, one octave up): every
    // verb that generates a build graph rides ONE law. owned/kept OUTLIVE
    // the strip: argv points into owned for the whole of main.
    std::vector<std::string> owned;
    owned.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--system-deps") {
            g_system_deps = true;
            continue;
        }
        if (a == "--use-vcpkg") {
            g_use_vcpkg = true;
            continue;
        }
        if (a == "--respect-env") {
            g_respect_env = true;
            continue;
        }
        if (a == "--offline") {
            g_offline = true;
            continue;
        }
        if (a == "--sanitize" || a.rfind("--sanitize=", 0) == 0) {
            std::string v;
            if (a.rfind("--sanitize=", 0) == 0) {
                v = a.substr(11);
            } else {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--sanitize' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                v = argv[++i];
            }
            if (v.empty()) {
                std::fputs("vcpm: error: flag '--sanitize' requires a"
                           " value\n",
                           stderr);
                return 1;
            }
            // THE CLOSED SET, validated at strip time: the spec's own words
            // (asan|ubsan|tsan). An unknown member dies HERE, naming it —
            // never a mystery flag surfacing at link time.
            size_t pos = 0;
            bool ok = true;
            while (pos <= v.size()) {
                const size_t comma = v.find(',', pos);
                const std::string member =
                    v.substr(pos, comma == std::string::npos
                                      ? std::string::npos
                                      : comma - pos);
                if (member != "asan" && member != "ubsan" &&
                    member != "tsan") {
                    std::fprintf(stderr,
                                 "vcpm: error: unknown sanitizer \"%s\" (the"
                                 " closed set: asan, ubsan, tsan)\n",
                                 member.c_str());
                    ok = false;
                    break;
                }
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
            if (!ok) return 1;
            g_sanitize = v;
            continue;
        }
        // The per-invocation build flags — boolean, no value (the
        // --respect-env / --offline shape). Stripped HERE, before verb
        // dispatch: every verb that generates a graph rides ONE law.
        if (a == "--lto") {
            g_lto = true;
            continue;
        }
        if (a == "--coverage") {
            g_coverage = true;
            continue;
        }
        if (a == "--lint") {
            g_lint = true;
            continue;
        }
        if (a == "--vendor-dir" || a.rfind("--vendor-dir=", 0) == 0) {
            std::string v;
            if (a.rfind("--vendor-dir=", 0) == 0) {
                v = a.substr(13);
            } else {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--vendor-dir' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                v = argv[++i];
            }
            if (v.empty()) {
                std::fputs("vcpm: error: flag '--vendor-dir' requires a"
                           " value\n",
                           stderr);
                return 1;
            }
            g_vendor_dir = v;
            continue;
        }
        owned.push_back(std::move(a));
    }
    // THE CHANNEL PAIRING LAW — --use-vcpkg and --system-deps are opposites
    // (force the vcpkg channel vs force the host channel). Both at once is a
    // contradiction; the death names BOTH (a silent pick is a lie).
    if (g_use_vcpkg && g_system_deps) {
        std::fputs("vcpm: error: flags '--use-vcpkg' and '--system-deps'"
                   " are contradictory (force the vcpkg channel vs force the"
                   " host channel)\n",
                   stderr);
        return 1;
    }
    // The pairing law — a vendor dir means NOTHING online (the
    // online channel ignores it, and a silent ignore is a lie). --offline
    // alone IS legal (vcpm test --offline): the death names the pairing
    // only when a git dep actually needs a vendored source.
    if (!g_vendor_dir.empty() && !g_offline) {
        std::fputs("vcpm: error: flag '--vendor-dir' needs '--offline'\n",
                   stderr);
        return 1;
    }
    // The AMBIENT TWIN — VCPM_DISTRO_MODE=1 is the switch without
    // the flag: sandboxed buildds cannot rewrite argv, but they own the env.
    if (const char* dm = std::getenv("VCPM_DISTRO_MODE");
        dm != nullptr && std::string(dm) == "1")
        g_respect_env = true;
    std::vector<char*> kept;
    kept.reserve(owned.size());
    for (auto& a : owned) kept.push_back(a.data());
    argc = static_cast<int>(kept.size());
    argv = kept.data();
    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    const std::string_view verb = argv[1];
    if (verb == "--help" || verb == "-h") {
        usage(stdout);
        return 0;
    }
    if (verb == "--version") {
        std::printf("vcpm %s\n", k_version);
        return 0;
    }
    if (verb == "init") return cmd_init(argc - 2, argv + 2);
    if (verb == "package") return cmd_package(argc - 2, argv + 2);
    if (verb == "validate") return cmd_validate(argc - 2, argv + 2);
    if (verb == "install") return cmd_install(argc - 2, argv + 2);
    if (verb == "uninstall") return cmd_uninstall(argc - 2, argv + 2);
    if (verb == "doctor") return cmd_doctor(argc - 2, argv + 2);
    if (verb == "config") return cmd_config(argc - 2, argv + 2);
    if (verb == "compdb") return cmd_compdb(argc - 2, argv + 2);
    if (verb == "export") return cmd_export(argc - 2, argv + 2);
    if (verb == "sbom") return vcpm::cli::cmd_sbom(argc - 2, argv + 2);
    if (verb == "add") return vcpm::cli::cmd_add(argc - 2, argv + 2);
    if (verb == "remove") return vcpm::cli::cmd_remove(argc - 2, argv + 2);
    // The hidden easter-egg verb — never rides usage() until someone
    // goes looking (that is the egg's whole job).
    if (verb == "colors") return cmd_colors(argc - 2, argv + 2);
    if (verb == "build") return execute(argc - 2, argv + 2, nullptr, false);
    if (verb == "test") return cmd_test(argc - 2, argv + 2);
    if (verb == "run") {
        // The disambiguation law (same rule as `vcpm test`): a file
        // argument IS the manifest path; a non-file argument is a script
        // NAME — `vcpm run <name>` runs any declared script (npm's `npm run`
        // lineage). Built-in verbs always win over same-named scripts; this
        // is the universal escape hatch that reaches every declared one.
        const int rargc = argc - 2;
        char** rargv = argv + 2;
        if (rargc >= 1) {
            std::error_code ec;
            if (!fs::is_regular_file(rargv[0], ec))
                return execute(0, nullptr, rargv[0], false);
        }
        return execute(rargc, rargv, "start", false);
    }
    std::fprintf(stderr, "vcpm: unknown command '%s'\n", argv[1]);
    usage(stderr);
    return 1;
}