// src/vcpm/resolution.hpp — the resolution kernels.
//
// The terrain between a parsed manifest and a buildable graph: the when-fold
// (platform predicates folded at the MODEL level), the target axis (--target
// resolves ONE closed toolchain profile), and the seven resolution kernels
// (external deps, the SDK/prebuilt locators, plugins, registry, git, path
// deps, prebuilt channel). Resolution dies BEFORE anything is generated or
// written — a bad axis or a missing dep produces a diagnostic, never a
// half-built artifact.
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "vcpm/cli_util.hpp" // platform_id
#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "vcpm/plugins.hpp"

namespace vcpm::cli {

// Fold every matching "when" block into its target, at the MODEL level:
// src, defines and DEPS merge. A block matches when EVERY predicate list
// the block CARRIES contains the platform's value (AND across predicate
// kinds, OR within a list); a list the block does not carry does not
// filter; a block with no predicates matches unconditionally. The deps
// merge channel is project-GLOBAL, FIRST-WINS: a top-level declaration
// stands; the block only ADDS names the project has not constrained.
void merge_when_blocks(vcpm::manifest::model& m, const platform_id& plat);

// ${triplet} — the include-path variable, resolved against the installed
// vcpkg triplet: a manifest writes .dependencies/installed/${triplet}/...
// and the build substitutes the one triplet directory scan_triplets finds —
// the same value the libs-form -I synthesis rides, so the two never drift.
// Honest death: ${triplet} with no installed triplet (it implies deps are
// installed) or with more than one (ambiguous) is named, never guessed. A
// manifest that never writes ${triplet} is a no-op — no scan, no demand.
bool expand_triplet_vars(vcpm::manifest::model& m, const std::string& root_s);

// Resolve the --target axis: flag beats env; no flag and no env = the
// native build. On success the profile is live in the CLI globals; on
// failure a diagnostic is already on stderr and the caller returns 1.
bool resolve_target_axis(std::vector<std::string>& args);

// The registry's OWN head (`git -C "$VCPKG_ROOT" rev-parse HEAD`) — the
// honest baseline source, never a hardcoded sha. TOTAL: unset, empty, or
// unprobeable registry -> "" (empty string), and pinning degrades to
// permissive resolution with an honest note.
std::string probe_registry_baseline();

// Link flags come from pkg-config, not filename archaeology: every
// top-level dep with a string spec is queried (--cflags, --libs) with
// PKG_CONFIG_PATH pointed at the triplet's pkgconfig dir — exact transitive
// link order, system libs, and -D defines for free. The libs-form rides
// the vcpkg channel's documented triplet layout (synthesized -I/-L/-l,
// declaration order preserved — link order is semantic).
bool resolve_external_deps(
    const std::string& origin, const std::string& root_s,
    const std::map<std::string, vcpm::manifest::dep_spec>& deps,
    std::map<std::string, vcpm::ninja::external_dep_flags>& out);

// The vendor SDK locator channel: sdk-kind deps are CONSUMED here (erased
// from the dep map once resolved, so the vcpkg channel never sees them);
// the prebuilt-kind rides the same lane. TWO LANES — the PER-TARGET lane
// resolves a target's sdk_dep_names into ITS OWN flags; the GLOBAL lane
// keeps the bake for deps bound only at top level (they ride every target).
bool resolve_sdk_deps(
    vcpm::manifest::model& m,
    std::map<std::string, vcpm::ninja::external_dep_flags>& out,
    const std::string& project_root);

struct plugin_orchestration {
    std::vector<vcpm::plugins::plugin_plan> plans; // target-name sorted
    std::vector<std::string> errors;               // collected, never thrown
};

// The plugin orchestration, shared by build / doctor / install: resolve the
// plugins with >=1 target binding, invoke one-per-plugin-type-target
// (target-name sorted — determinism is a law), validate every response
// against the closed wire protocol, and collect honest diagnostics.
plugin_orchestration resolve_plugins(
    const vcpm::manifest::model& m, const std::string& root_s,
    const std::map<std::string, vcpm::ninja::external_dep_flags>& ext_deps);

// The plugin-error exit channel: every diagnostic carries the manifest path.
void report_plugin_errors(const std::string& manifest_path,
                          const std::vector<std::string>& errors);

// Registry deps — the forwarding law: a vcpm-git registry forwards to
// base + "/" + package (all trailing slashes stripped, exactly one
// separator joined) and the dep is rewritten IN PLACE to git-kind; a vcpkg
// registry forwards as a bare name (the key is already the package name).
// Root-level scope only — nested registry deps die in the merger.
bool resolve_registry_deps(vcpm::manifest::model& root,
                           const std::string& origin);

// Git deps: clone/fetch each into .dependencies/vcpm/<name>/, check out the
// demanded commit, and record the evidence (full sha, verbatim from
// `git rev-parse HEAD` — never from hope). The pin hierarchy, npm's own
// law: a manifest "rev" pin WINS over the lock; otherwise the lock's commit
// WINS; otherwise local truth. After resolution each entry is rewritten IN
// PLACE to path-kind, so merge_path_deps consumes it transparently.
bool resolve_git_deps(vcpm::manifest::model& root, const std::string& origin,
                      const std::filesystem::path& root_dir,
                      const vcpm::lockfile::model& lock,
                      std::map<std::string, vcpm::lockfile::git_pin>& pins_out);

// Merge every path-kind dep of the root model, transitively. Returns false
// (with fully-formed diagnostics printed) when a dep manifest is missing,
// schema-broken, the graph cycles, or a target name collides. On success
// the root model IS the merged graph: dep lib targets ride alongside the
// root's own, app/test targets carry the ambient lib names in their deps,
// and m.deps holds only vcpkg-channel entries.
bool merge_path_deps(vcpm::manifest::model& root,
                     const std::string& root_manifest,
                     std::map<std::string,
                               vcpm::ninja::external_dep_flags>* ext_out,
                     const vcpm::lockfile::model* lock,
                     std::map<std::string, vcpm::lockfile::git_pin>* git_pins,
                     const platform_id& plat,
                     std::map<std::string, std::vector<std::string>>*
                         graph_out);

// The prebuilt channel: prebuilt-kind deps are fetched + SHA-256-verified
// HERE, then ERASED from the install map (a prebuilt archive is not a
// vcpkg port). THE TAMPER LAW: a digest mismatch deletes the tainted
// archive and dies naming expected AND actual. THE DIGEST LAW runs FIRST
// (a missing map entry dies before a single byte is fetched).
bool resolve_prebuilt_deps(
    std::map<std::string, vcpm::manifest::dep_spec>& deps,
    const std::filesystem::path& deps_dir, bool& had_prebuilt,
    const vcpm::lockfile::model* lock,
    std::map<std::string, vcpm::lockfile::prebuilt_pin>* pins_out);

} // namespace vcpm::cli