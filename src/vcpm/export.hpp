// src/vcpm/export.hpp — the export organ: `vcpm export`, the IDE doorway.
#pragma once

namespace vcpm::cli {

// `vcpm export <ide> --out <dir> [vcpm.json]` — lower the RESOLVED graph
// into the canonical deterministic JSON IR (export-ir.json) and render the
// multi-file IDE bundle from it. The closed IDE set: vs2022 | xcode.
int cmd_export(int argc, char** argv);

}  // namespace vcpm::cli
