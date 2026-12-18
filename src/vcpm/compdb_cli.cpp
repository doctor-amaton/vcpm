// src/vcpm/compdb_cli.cpp — the compdb CLI organ: the LSP contract on
// demand.
#include "vcpm/compdb_cli.hpp"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "vcpm/build.hpp"
#include "vcpm/cli_state.hpp"
#include "vcpm/resolution.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

// --- Compdb — the LSP contract on demand --------------------------------
//
// The lenient contract (same as cmd_install): the first non-flag token is the
// manifest path; --link places a root-relative symlink at the project root
// (the universal clangd/VS Code/Neovim convention; the DB FILENAME is law).
int cmd_compdb(int argc, char** argv) {
    // The axis is stripped first — --target is a known citizen
    // here, not an "unknown flag".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    bool link = false;
    std::string manifest;
    for (const auto& arg : args) {
        const std::string_view a = arg;
        if (a == "--link") {
            link = true;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%s'\n",
                         std::string(a).c_str());
            return 1;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";

    const auto g = generate_project(manifest);
    if (!g.ok) return 1;
    // For THIS verb the DB is the product: its failure is the command's
    // failure (the honest warning already rode stderr from birth_compile_db).
    if (!g.db_ok) return 1;

    if (link) {
        const fs::path link_path = fs::path(g.root_s) / "compile_commands.json";
        const std::string target = g_build_prefix + "/compile_commands.json";
        std::error_code ec;
        // Sacred law: a REGULAR FILE in the way is an honest error, never
        // clobbered. Symlinks (including dangling ones) are vcpm's own
        // output — recreated idempotently.
        if (fs::symlink_status(link_path, ec).type() == fs::file_type::regular) {
            std::fprintf(stderr,
                         "vcpm: error: %s is a regular file; refusing to "
                         "clobber it with a symlink\n",
                         link_path.string().c_str());
            return 1;
        }
        fs::remove(link_path, ec); // no-op if absent; removes the link itself
        fs::create_symlink(target, link_path, ec);
        if (ec) {
            std::fprintf(stderr, "vcpm: error: cannot link %s -> %s: %s\n",
                         link_path.string().c_str(), target.c_str(),
                         ec.message().c_str());
            return 1;
        }
    }

    std::printf("vcpm: wrote %s (%zu entries)\n",
                (fs::path(g.root_s) / ".build" / "compile_commands.json")
                    .string()
                    .c_str(),
                g.db_entries);
    return 0;
}

}  // namespace vcpm::cli
