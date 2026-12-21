// src/vcpm/install.hpp — the install/uninstall organ: the generated vcpkg
// manifest, the preflight trio, and the two command handlers.
#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "vcpm/channel_policy.hpp"
#include "vcpm/hostdeps.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"

namespace vcpm::cli {

// THE SYSTEM-FIRST PROBE: does the host's OWN pkg-config resolve this dep?
// The ONE probe the channel decision rides (install + doctor consult the
// same binary — PKG_CONFIG env wins, PATH fallback). A missing pkg-config
// degrades to "not resolvable" (the vcpkg channel), never a fabricated skip.
bool host_pkg_config_resolves(const std::string& name);

// Author the generated .dependencies/vcpkg.json — the ONE file vcpm writes
// for vcpkg. Shared by install and doctor so the dry-run oracle sees one
// channel, never two that can drift. `system_channel` is the set of deps the
// CHANNEL DECISION (channel_policy::decide) sent to the pkg-config channel —
// the writer is TOLD, never re-probes (ONE CHANNEL LAW).
bool write_generated_vcpkg_manifest(
    const vcpm::manifest::model& m, const std::filesystem::path& deps_dir,
    const std::map<std::string, std::string>& lock_deps,
    const std::set<std::string>& system_channel);

// THE PROVENANCE REPORT (V2.2-R1): the per-dep channel + version — the
// elevation-free query lane made visible. ONE CHANNEL LAW (V2.3): the
// channel rides the SAME decision the install rides (channel_policy::decide,
// driven by `pol`); doctor never prompts, so an "ask" dep falls back per
// config. The version probes the host's own pkg-config; the vcpkg-channel
// version rides the lock (the resolution history). Never fetches, never
// installs — a report, not a resolver.
std::string dep_provenance(const std::string& name,
                           const vcpm::manifest::dep_spec& spec,
                           const vcpm::lockfile::model& lock,
                           const vcpm::channel_policy::rules& pol);

// Render the preflight verdict. Install wants a terse fail-fast; doctor wants
// the full picture (verbose adds the satisfied line + the detected manager).
// Returns true when something is missing.
bool print_preflight(const vcpm::hostdeps::PreflightReport& report,
                     bool verbose);

// The probe cache wraps both preflight paths identically — load (seed only
// when the OS key matches), probe, then re-key + save the fresh satisfied
// set. A PERFORMANCE layer: cache I/O never breaks a build.
vcpm::hostdeps::PreflightReport run_preflight_cached(
    const std::string& plan_text, vcpm::hostdeps::PkgManager pm,
    const std::vector<vcpm::hostdeps::sysdep>& declared);

// `vcpm install` — resolve, build, and (on explicit intent) stage the
// project's deps and targets.
int cmd_install(int argc, char** argv);

// `vcpm uninstall` — hash-verified removal of exactly what the receipt can
// prove is ours.
int cmd_uninstall(int argc, char** argv);

}  // namespace vcpm::cli