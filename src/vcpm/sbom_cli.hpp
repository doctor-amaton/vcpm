// src/vcpm/sbom_cli.hpp — the `vcpm sbom` command.
#pragma once

namespace vcpm::cli {

// `vcpm sbom` — fill the document model from the resolved graph + license
// evidence, then emit a deterministic CycloneDX 1.6 or SPDX 2.3 document.
int cmd_sbom(int argc, char** argv);

} // namespace vcpm::cli