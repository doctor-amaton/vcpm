// src/vcpm/init.hpp — the init organ: `vcpm init`, the zero-friction
// scaffold.
#pragma once

namespace vcpm::cli {

// `vcpm init [--app|--lib]` — scaffold an idiomatic, immediately buildable
// project in the CURRENT directory (refuses to overwrite).
int cmd_init(int argc, char** argv);

}  // namespace vcpm::cli
