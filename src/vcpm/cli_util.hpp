// src/vcpm/cli_util.hpp — the CLI's shared input helpers.
//
// Lockfile reading and positional diagnostics are the CLI's common front
// door: every verb that reads vcpm.lock or reports parse errors goes
// through here, so the diagnostic format is one definition, not N.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "vcpm/json.hpp"
#include "vcpm/lockfile.hpp"

namespace vcpm::cli {

// Prints each error as `origin:line:col: error: message` on stderr and
// returns the process exit code (1).
int print_diagnostics(const std::string& origin,
                      const std::vector<vcpm::json::error>& errors);

// Reads + validates the project's vcpm.lock, when one exists. Install and
// doctor read it through THIS one channel — no drift between the two. A
// missing lock is not an error (it is born on the first successful
// install); a corrupt or wrong-shape one is diagnosed positionally and
// fails the command BEFORE vcpkg runs. Returns the full lock model (both
// channels: vcpkg version pins + git pins) via `out`; false means
// "diagnostics printed, exit nonzero".
bool read_lockfile(const std::filesystem::path& root,
                   vcpm::lockfile::model& out);

// Scans a directory for triplet subdirectories; returns sorted names.
// A triplet is a PREFIX: it holds include/ or lib/ (the vcpkg layout
// protocol). vcpkg also drops a metadata dir beside the triplet dirs
// (vcpkg_installed/vcpkg/{status,manifest-info.json,...}); the structural
// rule is name-independent: whatever future vcpkg metadata appears, only
// prefixes count as triplets.
std::vector<std::string> scan_triplets(const std::string& dir_s);

} // namespace vcpm::cli