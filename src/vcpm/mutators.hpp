// src/vcpm/mutators.hpp — the `vcpm add` / `vcpm remove` dependency mutators.
#pragma once

namespace vcpm::cli {

// `vcpm add <name>[@<spec>] [--git <url> [--tag <t> | --rev <r>]]
// [--path <dir>] [--registry <r> --package <p>] [--scope <s>] [vcpm.json]`
// — declares a dependency into vcpm.json, keeping the file's bytes.
int cmd_add(int argc, char** argv);

// `vcpm remove <name> [vcpm.json]` — excises a dependency from vcpm.json.
int cmd_remove(int argc, char** argv);

} // namespace vcpm::cli