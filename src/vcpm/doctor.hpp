// src/vcpm/doctor.hpp — the doctor organ: `vcpm doctor`, the host-
// prerequisite report.
#pragma once

namespace vcpm::cli {

// `vcpm doctor [vcpm.json]` — answer "will this host build this
// manifest's dep graph?" without installing anything: author the
// generated vcpkg manifest, run the dry-run oracle, resolve + probe the
// graph, print the verdict. Exits nonzero when a prerequisite is
// missing, so CI can gate on it.
int cmd_doctor(int argc, char** argv);

}  // namespace vcpm::cli
