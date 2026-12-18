// src/vcpm/sbom.hpp — V23-R5: DETERMINISTIC SBOM EMITTERS.
//
// The drawn spec's SBOM scope: given the resolved project's components (the
// root + every transitive dependency, each carrying its license evidence from
// licenses.hpp), emit spec-compliant CycloneDX 1.6 and SPDX 2.3 JSON documents.
//
// THE REPRODUCIBLE-BUILD INVARIANT (the spec's own word): wall-clock
// timestamps are OMITTED by default, and every array that order matters is
// sorted lexicographically — so two emissions of the same document are
// BYTE-IDENTICAL across runs and machines. nlohmann's default object type is a
// sorted map (object keys come out alphabetical — deterministic for free);
// arrays keep insertion order, so the emitter sorts them explicitly.
//
// THE HONOR LAW (licenses.hpp's law, inherited): a license is only ever
// reported when a source states it. `license` is an SPDX expression or
// "NOASSERTION"; `sha256` is "" when no hash exists (the emitter omits the
// hashes array — an empty hash is not a hash). vcpm never fabricates.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace vcpm::sbom {

// One component of the SBOM — the project root or a resolved dependency.
// `purl` is the canonical component identifier: the sort key, the CycloneDX
// bom-ref, and the ref in dependency edges. `license` is an SPDX expression or
// "NOASSERTION" (the honor law). `sha256` is "" when no hash is available.
// `scope` is "required" or "optional" (test-only deps); empty means "required".
struct component {
    std::string name;
    std::string version;
    std::string purl;
    std::string license;
    std::string sha256;
    std::string scope;
    std::vector<std::string> depends_on; // purls of the components this one needs
};

// The SBOM document: the root component + every transitive dependency.
struct document {
    component root;
    std::vector<component> components;
};

namespace detail {

// The effective scope (empty -> "required", the model's default).
inline std::string scope_of(const component& c) {
    return c.scope.empty() ? std::string("required") : c.scope;
}

// A sorted COPY of a purl list — determinism is a law, not a hope.
inline std::vector<std::string> sorted(const std::vector<std::string>& v) {
    std::vector<std::string> out = v;
    std::sort(out.begin(), out.end());
    return out;
}

// THE SORT LAW: components lexicographically by canonical id (purl). A copy;
// the input order is never mutated, so the caller's document is untouched.
inline std::vector<component> sorted_components(const std::vector<component>& v) {
    std::vector<component> out = v;
    std::sort(out.begin(), out.end(), [](const component& a, const component& b) {
        return a.purl < b.purl;
    });
    return out;
}

// The component's canonical reference: its purl when present, else its name (a
// component without a purl is still a component).
inline std::string ref_of(const component& c) {
    return c.purl.empty() ? c.name : c.purl;
}

// One CycloneDX component object. THE HONOR LAW: licenses ride only when
// stated; a hash rides only when one exists (an empty sha256 emits NOTHING —
// an empty hash is not a hash).
inline nlohmann::json cdx_component(const component& c) {
    nlohmann::json j;
    j["bom-ref"] = ref_of(c);
    j["type"] = "library";
    j["name"] = c.name;
    if (!c.version.empty()) j["version"] = c.version;
    if (!c.purl.empty()) j["purl"] = c.purl;
    if (!c.license.empty()) {
        nlohmann::json lic = nlohmann::json::object();
        lic["id"] = c.license;
        nlohmann::json entry = nlohmann::json::object();
        entry["license"] = lic;
        nlohmann::json lics = nlohmann::json::array();
        lics.push_back(entry);
        j["licenses"] = lics;
    }
    if (!c.sha256.empty()) {
        nlohmann::json h = nlohmann::json::object();
        h["alg"] = "SHA-256";
        h["content"] = c.sha256;
        nlohmann::json hashes = nlohmann::json::array();
        hashes.push_back(h);
        j["hashes"] = hashes;
    }
    j["scope"] = scope_of(c);
    return j;
}

} // namespace detail

// Emit a deterministic CycloneDX 1.6 JSON document. THE REPRODUCIBLE LAW: no
// wall-clock timestamp; the components array and every dependency edge are
// sorted, so two emissions of one document are BYTE-IDENTICAL.
inline std::string emit_cyclonedx(const document& doc) {
    nlohmann::json root;
    root["bomFormat"] = "CycloneDX";
    root["specVersion"] = "1.6";
    root["version"] = 1;

    // metadata.component — the project root.
    nlohmann::json metadata;
    metadata["component"] = detail::cdx_component(doc.root);
    root["metadata"] = metadata;

    // components — every transitive dependency, sorted by purl.
    auto comps = detail::sorted_components(doc.components);
    nlohmann::json components = nlohmann::json::array();
    for (const auto& c : comps) components.push_back(detail::cdx_component(c));
    root["components"] = components;

    // dependencies — one entry per component that HAS edges (the root rides
    // too), ref -> dependsOn, the edge list sorted.
    nlohmann::json dependencies = nlohmann::json::array();
    auto add_edges = [&dependencies](const component& c) {
        if (c.depends_on.empty()) return;
        nlohmann::json d;
        d["ref"] = detail::ref_of(c);
        d["dependsOn"] = detail::sorted(c.depends_on);
        dependencies.push_back(d);
    };
    add_edges(doc.root);
    for (const auto& c : comps) add_edges(c);
    root["dependencies"] = dependencies;

    return root.dump();
}

// Emit a deterministic SPDX 2.3 JSON document. THE REPRODUCIBLE LAW: no
// creation timestamp; packages and relationships ride in a fixed order. The
// root package is DESCRIBEd by the document; the root DEPENDS_ON each of its
// components (purls resolved to SPDXIDs, sorted).
inline std::string emit_spdx(const document& doc) {
    nlohmann::json root;
    root["spdxVersion"] = "SPDX-2.3";
    root["dataLicense"] = "CC0-1.0";
    root["SPDXID"] = "SPDXRef-DOCUMENT";
    root["name"] = doc.root.name;
    root["documentNamespace"] = "https://spdx.org/spdxdocs/vcpm-" + doc.root.purl;

    nlohmann::json creators = nlohmann::json::array();
    creators.push_back("Tool: vcpm");
    nlohmann::json creation_info;
    creation_info["creators"] = creators;
    root["creationInfo"] = creation_info;

    // Packages: the root first, then the components sorted by purl. SPDXIDs are
    // positional (deterministic for a given document); a purl -> SPDXID map
    // wires the relationship edges.
    std::vector<component> all;
    all.push_back(doc.root);
    auto comps = detail::sorted_components(doc.components);
    for (const auto& c : comps) all.push_back(c);

    std::vector<std::string> spdx_ids;
    std::map<std::string, std::string> purl_to_id;
    for (std::size_t i = 0; i < all.size(); i++) {
        spdx_ids.push_back("SPDXRef-Package-" + std::to_string(i));
        if (!all[i].purl.empty()) purl_to_id[all[i].purl] = spdx_ids.back();
    }

    nlohmann::json packages = nlohmann::json::array();
    for (std::size_t i = 0; i < all.size(); i++) {
        const component& c = all[i];
        nlohmann::json p;
        p["SPDXID"] = spdx_ids[i];
        p["name"] = c.name;
        if (!c.version.empty()) p["versionInfo"] = c.version;
        p["downloadLocation"] = "NOASSERTION";
        const std::string lic = c.license.empty() ? "NOASSERTION" : c.license;
        p["licenseConcluded"] = lic;
        p["licenseDeclared"] = lic;
        p["filesAnalyzed"] = false;
        if (!c.purl.empty()) {
            nlohmann::json ref;
            ref["referenceCategory"] = "PACKAGE-MANAGER";
            ref["referenceType"] = "purl";
            ref["referenceLocator"] = c.purl;
            nlohmann::json refs = nlohmann::json::array();
            refs.push_back(ref);
            p["externalRefs"] = refs;
        }
        packages.push_back(p);
    }
    root["packages"] = packages;

    // Relationships: the DOCUMENT DESCRIBES the root; the root DEPENDS_ON each
    // of its components (purls resolved to SPDXIDs, sorted).
    nlohmann::json relationships = nlohmann::json::array();
    nlohmann::json describes;
    describes["spdxElementId"] = "SPDXRef-DOCUMENT";
    describes["relatedSpdxElement"] = spdx_ids[0];
    describes["relationshipType"] = "DESCRIBES";
    relationships.push_back(describes);

    std::vector<std::string> deps;
    for (const auto& purl : doc.root.depends_on) {
        auto it = purl_to_id.find(purl);
        if (it != purl_to_id.end()) deps.push_back(it->second);
    }
    for (const auto& dep : detail::sorted(deps)) {
        nlohmann::json rel;
        rel["spdxElementId"] = spdx_ids[0];
        rel["relatedSpdxElement"] = dep;
        rel["relationshipType"] = "DEPENDS_ON";
        relationships.push_back(rel);
    }
    root["relationships"] = relationships;

    return root.dump();
}

} // namespace vcpm::sbom