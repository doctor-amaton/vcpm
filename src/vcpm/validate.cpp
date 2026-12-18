// src/vcpm/validate.cpp — the validate organ: parse + schema-check.
#include "vcpm/validate.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "vcpm/cli_util.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/usage.hpp"

namespace vcpm::cli {

// --- validation -----------------------------------------------------------

int cmd_validate(int argc, char** argv) {
    if (argc < 1) {
        std::fputs("vcpm validate: missing manifest path\n", stderr);
        usage(stderr);
        return 1;
    }
    const std::string path = argv[0];
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n", path.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), path);
    if (vr.ok) return 0;
    return print_diagnostics(path, vr.errors);
}

}  // namespace vcpm::cli
