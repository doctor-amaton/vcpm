// src/vcpm/config_cli.hpp — the config CLI organ: `vcpm config`.
#pragma once

namespace vcpm::cli {

// `vcpm config [--check|--non-interactive] [vcpm.json]` — resolve the
// "config" block into .vcpmrc: prompt (TTY only), env, or defaults.
int cmd_config(int argc, char** argv);

}  // namespace vcpm::cli
