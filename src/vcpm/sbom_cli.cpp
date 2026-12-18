// src/vcpm/sbom_cli.cpp — the `vcpm sbom` command.
//
// `vcpm sbom` fill the document model from the resolved graph + license
// evidence, then emit a deterministic CycloneDX 1.6 or SPDX 2.3 document.
//
// THE HONOR LAW governs every channel: a license rides only when a source
// states it. The vcpkg channel reads the installed port's vcpkg.spdx.json;
// the native (path/git) channels read the package's own vcpm.json / LICENSE;
// the SDK channel reads the locator's declaration. A channel with no evidence
// degrades to NOASSERTION — honestly, never a fabrication, never a crash.
//
// THE REPRODUCIBLE LAW is inherited from the emitters: no wall-clock
// timestamp, every array sorted — two emissions of one graph are byte-identical.
#include "vcpm/sbom_cli.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include "vcpm/cli_util.hpp"
#include "vcpm/license_gate.hpp"
#include "vcpm/licenses.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/sbom.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

using vcpm::lic::build_prov_graph;
using vcpm::lic::dep_scope_exempt;
using vcpm::lic::license_policy_violation;
using vcpm::lic::prov_graph;

int cmd_sbom(int argc, char** argv) {
    std::string format = "cyclonedx";
    std::string out_path;
    std::string manifest; // empty = the default vcpm.json
    bool check_licenses = false; // the copyleft gate, not an emission
    bool full_closure = false;   // emit the transitive closure too
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--check-licenses") {
            check_licenses = true;
        } else if (a == "--full-closure") {
            full_closure = true; // the bean-counters' full graph
        } else if (a == "--format") {
            if (i + 1 >= argc) {
                std::fputs("vcpm: error: flag '--format' requires a value\n",
                           stderr);
                return 1;
            }
            format = argv[++i];
        } else if (a.rfind("--format=", 0) == 0) {
            format = a.substr(9);
        } else if (a == "--out") {
            if (i + 1 >= argc) {
                std::fputs("vcpm: error: flag '--out' requires a value\n",
                           stderr);
                return 1;
            }
            out_path = argv[++i];
        } else if (a.rfind("--out=", 0) == 0) {
            out_path = a.substr(6);
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        } else if (manifest.empty()) {
            manifest = a;
        }
    }
    if (format != "cyclonedx" && format != "spdx") {
        std::fprintf(stderr,
                     "vcpm: error: unknown SBOM format '%s' (expected "
                     "cyclonedx or spdx)\n",
                     format.c_str());
        return 1;
    }
    if (manifest.empty()) manifest = "vcpm.json";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const auto& model = vr.manifest;

    // The root + the deps dir (absolute WITHOUT symlink resolution — the
    // invocation contract's own posture, the install path's precedent).
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    // The lock is OPTIONAL here: a missing lock degrades honestly (the SBOM
    // still rides the declared graph), a corrupt one dies at parse time (the
    // total-parser law extends to the lock).
    vcpm::lockfile::model lock;
    if (!read_lockfile(root, lock)) return 1;

    // The vcpkg channel's triplet: scan .dependencies/installed/. EXACTLY one
    // triplet gives the evidence dir; zero (no install) or many (ambiguous)
    // degrade every vcpkg dep to NOASSERTION — the honor law, never a guess.
    std::string triplet;
    const auto triplets = scan_triplets((deps_dir / "installed").string());
    if (triplets.size() == 1) triplet = triplets[0];

    // Fill the document: the root, then one component per declared dep.
    vcpm::sbom::document doc;
    doc.root.name = model.name;
    doc.root.version = model.version;
    doc.root.purl = "pkg:generic/" + model.name +
                    (model.version.empty() ? "" : "@" + model.version);
    doc.root.license = model.license; // honor law: empty = absent

    for (const auto& kv : model.deps) {
        const std::string& name = kv.first;
        const auto& dep = kv.second;
        vcpm::sbom::component c;
        c.name = name;
        // The honor law's default: NO evidence. The channel calls below
        // REPLACE this wholesale; the registry / no-triplet branches keep it,
        // so every no-evidence dep degrades to the SAME honest NOASSERTION.
        vcpm::licenses::evidence ev;
        ev.license = "NOASSERTION";
        ev.source = "none";

        if (dep.source_kind.empty()) {
            // THE VCPKG CHANNEL: the resolved version rides the lock; the
            // license rides the installed port's own SPDX document.
            auto it = lock.deps.find(name);
            c.version = it != lock.deps.end() ? it->second : std::string();
            c.purl = "pkg:vcpkg/" + name +
                     (c.version.empty() ? "" : "@" + c.version);
            if (!triplet.empty())
                ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir,
                                                               triplet, name);
        } else if (dep.source_kind == "path") {
            // THE NATIVE (PATH) CHANNEL: the package's own vcpm.json / LICENSE.
            c.purl = "pkg:generic/" + name;
            ev = vcpm::licenses::from_native_package(
                fs::path(root_s) / dep.source_path, name);
        } else if (dep.source_kind == "git") {
            // THE NATIVE (GIT) CHANNEL: the clone at .dependencies/vcpm/<name>;
            // the resolved commit rides the lock's git pin.
            auto git_it = lock.git.find(name);
            c.version = git_it != lock.git.end() ? git_it->second.rev
                                                 : std::string();
            c.purl = "pkg:generic/" + name +
                     (c.version.empty() ? "" : "@" + c.version);
            ev = vcpm::licenses::from_native_package(deps_dir / "vcpm" / name,
                                                     name);
        } else if (dep.source_kind == "sdk") {
            // THE SDK CHANNEL: the locator's declaration IS the evidence.
            c.purl = "pkg:generic/" + name;
            auto sdk_it = model.sdks.find(name);
            if (sdk_it != model.sdks.end())
                ev = vcpm::licenses::from_sdk_locator(sdk_it->second, name);
        } else {
            // A registry dep (or any future kind): no installed evidence to
            // read at this point — the honest NOASSERTION degrade.
            c.purl = "pkg:generic/" + name;
        }

        c.license = ev.license;
        c.sha256 = ev.copyright_sha256;
        c.scope = dep.scope; // the scope rides the SBOM component
        doc.components.push_back(c);
        doc.root.depends_on.push_back(c.purl);
    }

    // --check-licenses runs the copyleft gate INSTEAD of emitting. The
    // evidence is already collected (the document above); the gate evaluates
    // the licensePolicy across it. A violation dies nonzero with the
    // provenance chain; a clean graph passes.
    if (check_licenses) {
        // THE TRANSITIVE PROVENANCE GRAPH — the shared builder (root +
        // top-level deps + the graph cache + the lock's git-pin edges).
        // Absent cache = honest degrade: the graph is the top-level deps
        // only, and the gate walks the top level only.
        const prov_graph graph = build_prov_graph(model, doc, lock, deps_dir);
        const std::string violation = license_policy_violation(graph, model);
        if (!violation.empty()) {
            std::fprintf(stderr, "vcpm: error: license policy violation: %s\n",
                         violation.c_str());
            return 1;
        }
        // The clean pass reports the exemption count when any dep was
        // exempted (the copyleft tool used locally, never shipped). The
        // count covers the whole closure the gate walked (the root is not a
        // dep; transitive deps are unscoped, never exempt).
        size_t exempt = 0;
        if (model.license_policy.has_policy)
            for (const auto& kv : graph.nodes) {
                if (kv.first == graph.root) continue;
                if (dep_scope_exempt(kv.second.scope, model.license_policy))
                    ++exempt;
            }
        const size_t checked = (graph.nodes.size() - 1) - exempt;
        if (exempt > 0)
            std::printf("vcpm: license policy: clean (%zu dep%s checked, "
                        "%zu exempt)\n",
                        checked, checked == 1 ? "" : "s", exempt);
        else
            std::printf("vcpm: license policy: clean (%zu dep%s checked)\n",
                        checked, checked == 1 ? "" : "s");
        return 0;
    }

    // --full-closure widens the emitted SBOM to the FULL resolved graph (the
    // bean-counters' ask). The default SBOM stays top-level; the closure rides
    // the SAME graph the gate walks — one resolution, two consumers. Absent
    // cache = honest degrade: the closure is the top-level deps only and the
    // emission is unchanged.
    if (full_closure) {
        const prov_graph graph = build_prov_graph(model, doc, lock, deps_dir);
        // A name -> purl map of the current components (the edge targets).
        std::map<std::string, std::string> purl_of;
        for (const auto& c : doc.components) purl_of[c.name] = c.purl;
        // THE TRANSITIVE COMPONENTS: every graph node not already a component.
        // The purl is honest to the channel — a vcpkg package is pkg:vcpkg/...,
        // a native (git) package is pkg:generic/... (the honor law: a version
        // rides only when the evidence carries one).
        for (const auto& kv : graph.nodes) {
            const std::string& name = kv.first;
            if (name == graph.root) continue;
            if (purl_of.count(name)) continue; // already a component
            const auto& node = kv.second;
            vcpm::sbom::component c;
            c.name = name;
            c.version = node.version;
            c.license = node.license;
            if (node.channel == "vcpkg")
                c.purl = "pkg:vcpkg/" + name +
                         (node.version.empty() ? "" : "@" + node.version);
            else
                c.purl = "pkg:generic/" + name;
            doc.components.push_back(c);
            purl_of[name] = c.purl;
        }
        // THE EDGES: each component's depends_on = its graph deps' purls (the
        // emitter sorts them; a dep that is not a component is dropped, never a
        // dangling edge). The root's depends_on (the top-level deps) is untouched.
        for (auto& c : doc.components) {
            auto it = graph.nodes.find(c.name);
            if (it == graph.nodes.end()) continue;
            for (const auto& d : it->second.deps) {
                auto pit = purl_of.find(d);
                if (pit != purl_of.end()) c.depends_on.push_back(pit->second);
            }
        }
    }

    // Emit. THE REPRODUCIBLE LAW: the emitter's output is deterministic.
    const std::string text = (format == "spdx")
                                 ? vcpm::sbom::emit_spdx(doc)
                                 : vcpm::sbom::emit_cyclonedx(doc);
    if (out_path.empty()) {
        std::fputs(text.c_str(), stdout);
        std::fputc('\n', stdout);
    } else {
        std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write '%s'\n",
                         out_path.c_str());
            return 1;
        }
        out << text << "\n";
    }
    return 0;
}

} // namespace vcpm::cli