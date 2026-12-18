// src/vcpm/run.hpp — the run organ: the build-and-run engine behind
// `vcpm build`, `vcpm run`, `vcpm test`.
#pragma once

#include <string>
#include <vector>

namespace vcpm::cli {

// The pipeline: read → validate → deps guard → probe → emit → write →
// ninja → (optional) script. Returns the process exit code. `test_binaries`,
// when non-null, receives the root-relative test binary paths the plan
// produced (the manifest model, not the disk, is the source of test
// selection).
int execute(int argc, char** argv, const char* script_name, bool truncate_logs,
            std::vector<std::string>* test_binaries = nullptr);

// Runs a manifest script from the project root; when `truncate_logs` is set,
// only the last 40 lines of combined output reach the user.
int run_script(const std::string& root, const std::string& script,
               bool truncate_logs);

}  // namespace vcpm::cli
