// src/vcpm/package.hpp — the package organ: `vcpm package`, the release
// archive.
#pragma once

namespace vcpm::cli {

// `vcpm package [--format tar.zst|zip] [--prefix <dir>] [vcpm.json]` —
// bundle the STAGED install tree into a distributable archive, every file
// verified against the receipt first.
int cmd_package(int argc, char** argv);

}  // namespace vcpm::cli
