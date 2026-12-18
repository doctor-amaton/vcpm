// src/vcpm/license_gate.hpp — the licensePolicy copyleft gate.
//
// The provenance graph + the policy walk that judges it. ONE resolution,
// two consumers: the SBOM command (--check-licenses, --full-closure) and
// the manifest mutators (the add-time gate). THE HONOR LAW governs every
// channel: a license rides only when a source states it; a node with no
// evidence is NOASSERTION, never a fabrication.
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/sbom.hpp"

namespace vcpm::lic {

// One node per package the gate must judge: the root project, the
// top-level deps (their scopes from the manifest, their licenses from the
// channel evidence), and every transitive package the resolved graph
// reaches. Edges are "A depends on B".
struct prov_node {
    std::string license;           // the license the gate judges
    std::string version;           // the resolved version (evidence)
    std::string scope;             // "" = unscoped = gated
    std::vector<std::string> deps; // outgoing edges (dep names)
    // The channel a transitive node came from ("vcpkg" = the graph cache,
    // "git" = a lock git-pin edge, "" = a top-level dep). --full-closure
    // uses it to build the honest purl (a vcpkg package is pkg:vcpkg/...,
    // a native package is pkg:generic/...). The gate never reads it.
    std::string channel;
};

struct prov_graph {
    std::string root;                       // the project name
    std::map<std::string, prov_node> nodes; // name -> node (sorted)
};

// THE EXEMPTION LAW — a scoped dep the policy exempts is skipped by the
// gate. Scope is an open vocabulary (dev/ci/qa/staging/whatever);
// ignoreDevDeps exempts the "dev" scope; ignoreScopes exempts each named
// scope. An UNSCOPED dep is NEVER exempt (production is always gated) —
// the exemption is opt-in, never automatic.
bool dep_scope_exempt(const std::string& scope,
                      const vcpm::manifest::license_policy_block& policy);

// The provenance graph builder — root + top-level deps (their scopes from
// the manifest, their licenses from the channel evidence) + the
// transitive closure (the graph cache + the lock's git-pin edges). The
// top-level components ride as-is; the cache and the lock's git pins
// supply the transitive edges.
prov_graph build_prov_graph(const vcpm::manifest::model& model,
                            const vcpm::sbom::document& doc,
                            const vcpm::lockfile::model& lock,
                            const std::filesystem::path& deps_dir);

// Evaluate the manifest's licensePolicy across the provenance graph. THE
// FAILURE MODES (the manifest's own words): an explicit deny match, OR an
// unknown license (NOASSERTION / empty) when allowUnknown is explicitly
// false. Returns the first violation as the FULL provenance chain
// ("app -> mid -> dep (license)"); an empty string means clean. A project
// with NO licensePolicy has nothing to enforce — clean by construction.
// The walk covers the transitive closure, so a BURIED violation is caught
// and its whole chain named; the exemption law still applies per node.
std::string license_policy_violation(const prov_graph& graph,
                                     const vcpm::manifest::model& model);

} // namespace vcpm::lic