// src/vcpm/cli_util.hpp — the CLI's shared input helpers.
//
// Lockfile reading and positional diagnostics are the CLI's common front
// door: every verb that reads vcpm.lock or reports parse errors goes
// through here, so the diagnostic format is one definition, not N.
// The host-probe cluster lives here too: every "is X on PATH / what does
// uname say" question the CLI asks goes through one definition, measured
// rather than assumed.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "vcpm/json.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/ninja.hpp"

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

// The env accessor the CLI injects into the config loader (the injection
// law: tests fake everything, the CLI wires the real world).
std::string env_get(const std::string& name);

// --- host probes: measured, not assumed --------------------------------------

// True when `name` resolves on PATH (command -v). The probe law: every
// optional tool is gated on this, never assumed.
bool have_command(const std::string& name);

// One subprocess, one answer: combined stdout+stderr and the exit code.
// Preflight is the one place the CLI must READ a subprocess's output
// rather than just inherit it: the dry-run plan on stdout is data (the
// resolved graph), not terminal noise. stderr is folded in (2>&1);
// parse_plan ignores prose, so warnings cannot poison it.
struct captured_run {
    int code;
    std::string out;
};

captured_run capture(const std::string& cmd);

// Runs a shell command, capturing combined output; returns the exit code.
int capture_cmd(const std::string& cmd, std::string& out);

// Captures STDOUT only; stderr passes through to the terminal (honesty by
// passthrough). Used to query ninja's compdb — merging stderr into the
// JSON pipe would corrupt the payload. The exit code is deliberately not
// consulted: content validation (vcpm::compdb::render) is the authority.
std::string capture_stdout(const std::string& cmd);

// Trims surrounding whitespace.
std::string trim(const std::string& s);

// Probes the host toolchain: gcc family first, then clang. MSVC arrives
// with its own probe. The C channel rides cc alongside — a box with g++
// but no gcc (pathological) leaves cc empty and rule cc borrows cxx; the
// probe stays honest, the fallback is documented, never a hope.
vcpm::ninja::toolchain probe_toolchain(bool& found);

// The platform's OWN words: uname for os/arch, the compiler's -dumpmachine
// for the triple. Provenance over folklore: nothing is hardcoded about
// WHERE vcpm runs. An unprobeable identity is "" — which matches NO
// predicate list (honest non-match, never a fabricated one).
struct platform_id {
    std::string os;     // "linux" (uname -s, lowered); "" = unprobeable
    std::string arch;   // "x86_64" (uname -m); "" = unprobeable
    std::string triple; // "x86_64-pc-linux-gnu" (<cxx> -dumpmachine); "" = none
};

platform_id probe_platform(const vcpm::ninja::toolchain& tc);

// With the target axis live, the platform identity IS the profile's:
// declared os/arch win, the probe fills the gaps, and the profile triple
// ALWAYS wins (it names the build layout, so it names the predicate axis
// too). Native (no axis): probe_platform — the host's own words.
platform_id target_platform_identity(const vcpm::ninja::toolchain& tc);

// The platform identity from wherever the merge happens — install's wire
// AND the build's graph. Both commands must name the SAME deps, so both
// ride this one function. Best-effort compiler probe: no compiler on PATH
// leaves triple "" — triple predicates fail closed; os/arch still probe
// from uname.
platform_id current_platform_identity();

} // namespace vcpm::cli