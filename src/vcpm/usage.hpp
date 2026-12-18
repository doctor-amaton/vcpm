// src/vcpm/usage.hpp — the usage organ: the CLI's help text.
#pragma once

#include <cstdio>

namespace vcpm::cli {

// Prints the usage/help text to `out` (stderr on an error path, stdout
// for --help).
void usage(std::FILE* out);

}  // namespace vcpm::cli
