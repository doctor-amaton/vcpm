// src/vcpm/build.hpp — the build pipeline organ: the shared generation path
// (build/test/run/compdb all ride it) and its post-passes.
#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"

namespace vcpm::cli {

// ONE LAW, EVERY ENTRY: `vcpm build/test/run` and `vcpm compdb` share one
// generation path — read → validate → deps guard → toolchain probe → plugins
// → emit → write build.ninja → birth the compile DB. The build graph and the
// LSP database are the same graph seen twice; they cannot diverge.

struct project_generation {
    bool ok = false;
    std::string root_s;
    vcpm::manifest::model manifest;
    std::map<std::string, vcpm::ninja::external_dep_flags> ext_deps;
    std::vector<std::string> test_outputs;
    bool db_ok = false;    // Did .build/compile_commands.json get born?
    size_t db_entries = 0; // How many compile commands it holds
};

project_generation generate_project(const std::string& manifest);

int run_ninja(const std::string& root);

// The lint pass (--lint): clang-tidy over the compiled sources. Probe-gated
// (the probe law); warnings are reported, never fatal.
int run_lint_pass(const project_generation& g);

// The SONAME ABI check (V2.2): after a successful build, compare each
// consumer's NEEDED entries against the SONAME the versioned libs actually
// carry (readelf — evidence over declaration); a stale ABI link warns by
// name. Warnings only, never fatal; probe-gated (no readelf skips).
void check_abi_consistency(const project_generation& g);

}  // namespace vcpm::cli
