// src/vcpm/compdb_cli.hpp — the compdb CLI organ: `vcpm compdb`.
#pragma once

namespace vcpm::cli {

// `vcpm compdb [--link] [vcpm.json]` — the LSP contract on demand:
// birth .build/compile_commands.json; --link places a root-relative
// symlink at the project root (the universal clangd/VS Code/Neovim
// convention; the DB FILENAME is law).
int cmd_compdb(int argc, char** argv);

}  // namespace vcpm::cli
