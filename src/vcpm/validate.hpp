// src/vcpm/validate.hpp — the validate organ: `vcpm validate`.
#pragma once

namespace vcpm::cli {

// `vcpm validate <vcpm.json>` — parse + schema-check a manifest; exits
// nonzero on any diagnostic.
int cmd_validate(int argc, char** argv);

}  // namespace vcpm::cli
