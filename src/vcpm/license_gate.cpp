// src/vcpm/license_gate.cpp — the licensePolicy copyleft gate.
#include "vcpm/license_gate.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "vcpm/json.hpp"

namespace fs = std::filesystem;

namespace vcpm::lic {

namespace {

// The licensePolicy glob matcher: '*' matches any sequence, the policy's
// patterns are SPDX-id globs ("GPL-*", "AGPL-*"). The two-pointer wildcard
// match; no '?' or '[]' (the vocabulary is '*', exact, prefix,
// suffix). A pattern with no '*' is an exact match.
bool license_glob_match(const std::string& pat, const std::string& str) {
    std::size_t p = 0, s = 0;
    std::size_t star = std::string::npos, mark = 0;
    while (s < str.size()) {
        if (p < pat.size() && pat[p] == str[s]) {
            ++p;
            ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = s;
        } else if (star != std::string::npos) {
            p = star + 1;
            s = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

// THE CHAIN: the shortest path root -> ... -> target, rendered "a -> b -> c".
// A target the graph cannot reach (a malformed edge) degrades to "root ->
// target" - the chain names what it knows, honestly. BFS over a FIFO queue;
// deterministic (the graph's nodes are a sorted std::map).
std::string prov_chain(const prov_graph& g, const std::string& target) {
    std::map<std::string, std::string> prev;
    std::vector<std::string> queue{g.root};
    prev[g.root] = g.root;
    for (size_t head = 0; head < queue.size(); ++head) {
        const std::string& cur = queue[head];
        if (cur == target) break;
        auto it = g.nodes.find(cur);
        if (it == g.nodes.end()) continue;
        for (const auto& d : it->second.deps)
            if (prev.find(d) == prev.end()) {
                prev[d] = cur;
                queue.push_back(d);
            }
    }
    if (prev.find(target) == prev.end()) return g.root + " -> " + target;
    std::vector<std::string> path;
    for (std::string cur = target; cur != g.root; cur = prev[cur])
        path.push_back(cur);
    path.push_back(g.root);
    std::reverse(path.begin(), path.end());
    std::string chain = path[0];
    for (size_t i = 1; i < path.size(); ++i) chain += " -> " + path[i];
    return chain;
}

// THE GRAPH CACHE: .dependencies/vcpm-graph.json the vcpkg channel's
// depend-info closure, normalized and cached at install ({"graphVersion":N,
// "packages":{name:{version,license,deps}}}). ABSENT or MALFORMED = honest
// degrade (no transitive edges): the cache is vcpm's own artifact, and a
// corrupt one must never crash the gate. A cache package already a top level
// node gets its edges merged; a new package becomes a transitive node (the
// cache's license empty degrades to NOASSERTION and scope "" = gated).
void add_graph_cache(prov_graph& graph, const fs::path& deps_dir) {
    std::ifstream in(deps_dir / "vcpm-graph.json", std::ios::binary);
    if (!in) return; // absent: honest degrade
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto pr = vcpm::json::parse(ss.str(), "vcpm-graph.json");
    if (!pr.ok || !pr.value.is_object()) return; // malformed: honest degrade
    const auto& root = pr.value;
    if (!root.contains("packages") || !root["packages"].is_object()) return;
    for (auto it = root["packages"].begin(); it != root["packages"].end();
         ++it) {
        if (!it.value().is_object()) continue;
        prov_node n;
        const auto& pkg = it.value();
        if (pkg.contains("license") && pkg["license"].is_string())
            n.license = pkg["license"].get<std::string>();
        if (pkg.contains("version") && pkg["version"].is_string())
            n.version = pkg["version"].get<std::string>();
        if (pkg.contains("deps") && pkg["deps"].is_array())
            for (const auto& d : pkg["deps"])
                if (d.is_string() && !d.get<std::string>().empty())
                    n.deps.push_back(d.get<std::string>());
        auto existing = graph.nodes.find(it.key());
        if (existing == graph.nodes.end()) {
            if (n.license.empty()) n.license = "NOASSERTION";
            n.channel = "vcpkg"; // the cache is the vcpkg channel
            graph.nodes[it.key()] = n;
        } else {
            for (const auto& d : n.deps) {
                const auto& cur = existing->second.deps;
                if (std::find(cur.begin(), cur.end(), d) == cur.end())
                    existing->second.deps.push_back(d);
            }
        }
    }
}

// The lock's git-pin edges: a git dep's own vcpm.json
// demands. Merged as outgoing edges; a git dep not already a node becomes one
// (license NOASSERTION: its evidence is the native channel so we read separately;
// the gate degrades honestly rather than fabricate).
void add_lock_git_edges(prov_graph& graph,
                        const vcpm::lockfile::model& lock) {
    for (const auto& kv : lock.git) {
        if (kv.second.deps.empty()) continue;
        auto it = graph.nodes.find(kv.first);
        if (it == graph.nodes.end()) {
            prov_node n;
            n.license = "NOASSERTION";
            n.deps = kv.second.deps;
            n.channel = "git"; // a lock git-pin edge is the git channel
            graph.nodes[kv.first] = n;
        } else {
            for (const auto& d : kv.second.deps) {
                const auto& cur = it->second.deps;
                if (std::find(cur.begin(), cur.end(), d) == cur.end())
                    it->second.deps.push_back(d);
            }
        }
    }
}

} // namespace

bool dep_scope_exempt(const std::string& scope,
                      const vcpm::manifest::license_policy_block& policy) {
    if (scope.empty()) return false; // unscoped = production = gated
    if (scope == "dev" && policy.ignoreDevDeps) return true;
    for (const auto& s : policy.ignoreScopes)
        if (s == scope) return true;
    return false;
}

prov_graph build_prov_graph(const vcpm::manifest::model& model,
                            const vcpm::sbom::document& doc,
                            const vcpm::lockfile::model& lock,
                            const fs::path& deps_dir) {
    prov_graph graph;
    graph.root = model.name;
    prov_node root_node;
    for (const auto& c : doc.components)
        root_node.deps.push_back(c.name);
    graph.nodes[model.name] = root_node;
    for (const auto& c : doc.components) {
        prov_node n;
        n.license = c.license;
        n.version = c.version;
        n.scope = c.scope;
        graph.nodes[c.name] = n;
    }
    add_graph_cache(graph, deps_dir);
    add_lock_git_edges(graph, lock);
    return graph;
}

std::string license_policy_violation(const prov_graph& graph,
                                     const vcpm::manifest::model& model) {
    const auto& policy = model.license_policy;
    if (!policy.has_policy) return "";
    for (const auto& kv : graph.nodes) {
        const std::string& name = kv.first;
        if (name == graph.root) continue; // the project itself is not a dep
        const auto& node = kv.second;
        // a scoped dep the policy exempts is skipped
        // the copyleft tool used locally but not shipped.
        if (dep_scope_exempt(node.scope, policy)) continue;
        const std::string& lic = node.license;
        const bool unknown = lic.empty() || lic == "NOASSERTION";
        for (const auto& glob : policy.deny)
            if (license_glob_match(glob, lic))
                return prov_chain(graph, name) + " (" +
                       (unknown ? "NOASSERTION" : lic) + ") — denied by policy";
        if (unknown && !policy.allowUnknown)
            return prov_chain(graph, name) +
                   " (NOASSERTION) — unknown license, allowUnknown is false";
    }
    return "";
}

} // namespace vcpm::lic