// src/vcpm/resolution.cpp — the resolution kernels.
//
// The terrain between a parsed manifest and a buildable graph: the when-fold,
// the target axis, and the seven resolution kernels (external deps, the
// SDK/prebuilt locators, plugins, registry, git, path deps, prebuilt
// channel). The internals (the merger's stack frames, the git clone law, the
// target-flag puller) live in an anonymous namespace; the kernels are the
// public surface. Resolution dies BEFORE anything is generated or written —
// a bad axis or a missing dep produces a diagnostic, never an artifact.
#include "vcpm/resolution.hpp"

#include "vcpm/cli_state.hpp"
#include "vcpm/config.hpp"
#include "vcpm/dep_graph.hpp"
#include "vcpm/prebuilt.hpp"
#include "vcpm/toolchains.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace vcpm::cli {

// Fold every matching "when" block into its target, at the MODEL level:
// src, defines and DEPS merge. A block matches when EVERY predicate list
// the block CARRIES contains the platform's value (AND across predicate
// kinds, OR within a list); a list the block does not carry does not
// filter; a block with no predicates matches unconditionally.
//
// The deps merge channel. A matching block's deps fold into the
// project-GLOBAL dep map, FIRST-WINS (merge_path_deps's law: one package,
// one constraint) — the manifest's own top-level declaration stands, and a
// block can only ADD names the project has not already constrained.
//
// The systemLibs merge channel. A matching block's systemLibs fold
// into the TARGET's own link layer — append, declaration order within the
// channel (the defines precedent). A static archive has no link step:
// structural exclusion, same as custom targets vs defines.
void merge_when_blocks(vcpm::manifest::model& m, const platform_id& plat) {
    for (auto& tgt : m.targets) {
        for (const auto& wb : tgt.when) {
            bool match = true;
            if (!wb.os.empty())
                match = match &&
                        std::find(wb.os.begin(), wb.os.end(), plat.os) !=
                            wb.os.end();
            if (!wb.arch.empty())
                match = match &&
                        std::find(wb.arch.begin(), wb.arch.end(), plat.arch) !=
                            wb.arch.end();
            if (!wb.triple.empty())
                match = match &&
                        std::find(wb.triple.begin(), wb.triple.end(),
                                  plat.triple) != wb.triple.end();
            if (!match) continue;
            tgt.src.insert(tgt.src.end(), wb.src.begin(), wb.src.end());
            tgt.defines.insert(tgt.defines.end(), wb.defines.begin(),
                               wb.defines.end());
            // The systemLibs merge channel — the TARGET's own link
            // layer, append (the defines precedent: declaration order within
            // the channel; a static archive's link step does not exist —
            // structural exclusion, not policed).
            tgt.system_libs.insert(tgt.system_libs.end(),
                                   wb.system_libs.begin(),
                                   wb.system_libs.end());
            // The frameworks merge channel — the TARGET's own link
            // layer, append (the systemLibs precedent, same loop: Apple
            // framework names, -framework on link edges; a static archive
            // has no link step — structural exclusion).
            tgt.frameworks.insert(tgt.frameworks.end(),
                                  wb.frameworks.begin(),
                                  wb.frameworks.end());
            // The asm merge channel — the TARGET's own asm flags,
            // append (the defines precedent: declaration order within the
            // channel; the emitter rides them on the asm edges).
            tgt.asm_flags.insert(tgt.asm_flags.end(), wb.asm_flags.begin(),
                                 wb.asm_flags.end());
            // The exports merge channel — the TARGET's own ABI
            // allowlist, append (the defines precedent; the emitter sorts +
            // dedups, so declaration order within the channel is the wire's
            // truth, never the verdict).
            tgt.exports.insert(tgt.exports.end(), wb.exports.begin(),
                               wb.exports.end());
            // The deps merge channel — project-GLOBAL, FIRST-WINS
            // (merge_path_deps's law): a top-level declaration stands; the
            // block only ADDS names the project has not constrained.
            for (const auto& kv : wb.deps) {
                const vcpm::manifest::dep_spec spec =
                    vcpm::manifest::dep_spec_from_wire_string(kv.second);
                if (!m.deps.count(kv.first))
                    m.deps[kv.first] = spec;
                // The association law extends to the when-fold: a
                // block's sdk-kind dep is recorded on the OWNING target (the
                // fold adds to the GLOBAL map first-wins; the association is
                // the per-target fact that survives it). The prebuilt kind
                // rides the same lane.
                if ((m.deps[kv.first].source_kind == "sdk" ||
                     m.deps[kv.first].source_kind == "prebuilt") &&
                    std::find(tgt.sdk_dep_names.begin(),
                              tgt.sdk_dep_names.end(), kv.first) ==
                        tgt.sdk_dep_names.end())
                    tgt.sdk_dep_names.push_back(kv.first);
            }
        }
    }
}

namespace {

// --- The target axis ------------------------------------------------
//
// --target <triple|path> / --target=<...> / VCPM_TARGET resolve ONE closed
// toolchain profile (toolchains.hpp), which then IS the platform identity
// for "when" predicates. Flag beats env; the LAST flag wins. Resolution
// dies BEFORE anything is generated or written — a bad axis never produces
// an artifact (the resolve-or-die law, extended to the toolchain).

enum class target_flag_state { absent, found, malformed };

// Pull --target / --target=VALUE out of an argv slice (mutates: removes the
// flag and its value; the LAST occurrence wins — npm's own habit). A
// valueless flag is malformed: diagnosed here, fatal everywhere.
static target_flag_state take_target_flag(std::vector<std::string>& args,
                                          std::string& spec) {
    target_flag_state state = target_flag_state::absent;
    const std::string prefix = "--target=";
    for (size_t i = 0; i < args.size();) {
        if (args[i] == "--target") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr,
                             "vcpm: error: --target requires a value (a "
                             "builtin triple or a path to a toolchain "
                             "JSON)\n");
                return target_flag_state::malformed;
            }
            spec = args[i + 1];
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i),
                       args.begin() + static_cast<std::ptrdiff_t>(i) + 2);
            state = target_flag_state::found; // no ++i: the shifted element
                                              // slides into slot i — scan it
        } else if (args[i].rfind(prefix, 0) == 0) {
            spec = args[i].substr(prefix.size());
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i));
            state = target_flag_state::found;
        } else {
            ++i;
        }
    }
    return state;
}

// --- Path deps consumed in place ------------------------------------
//
// A deps value {"path": "..."} names a sibling vcpm package. Its LIB targets
// are lowered into the root model as first-class graph targets; its vcpkg-
// channel deps join the root's resolution guard; every app/test target in the
// merged graph rides the path-dep libs AMBIENTLY — injected into their
// declared deps, where the emitter's existing resolution machinery does the
// rest: public includes ride every compiled edge, static archives and shared
// libs (-l + rpath) ride every link edge. The merge happens at the MODEL
// level, before anything consumes the graph: one namespace, one coordinate
// system, one truth.
//
// Laws (each pinned by tests/test_path_deps.cpp):
//   1. ONLY LIB TARGETS LOWER — a dep's apps/tests/custom targets are the
//      dep's business, never the root graph's (proof: the ghost-source
//      dep_app fixture cannot fail the root build).
//   2. PATH REWRITING — the dep's src/include patterns are project-root
//      relative BY LAW; merging rewrites them root-relative ("../dep/src/
//      *.cpp"), so globs, -I flags, and ninja edges speak one coordinate
//      system. Absolute entries pass through.
//   3. ONE NAMESPACE — a target name claimed by two manifests dies, naming
//      both claimants. A path-dep cycle dies, naming the chain.
//   4. HONEST REFUSAL — git/registry source kinds die "not yet resolvable"
//      (the git and registry channels answer them). A missing dep manifest dies naming the
//      path. A schema-broken dep dies with the DEP's own file:line:col.
//   5. CHANNEL FLOW — the dep's vcpkg-channel deps join the root's map,
//      first-wins (the root's own pin is the truth). Path-kind entries are
//      CONSUMED (removed) from the root map: the vcpkg channel never sees
//      them (write_generated_vcpkg_manifest would otherwise leak "dep-math"
//      to vcpkg as a port name; resolve_external_deps would demand
//      pkg-config for nothing).

// Forward declarations — the merger's nested demands ride the
// ROOT's own resolution laws (definitions below; the merger is defined
// before them, so the names must be in sight here).
std::string rstrip_trailing_slashes(std::string s);
bool clone_git_package(const fs::path& root_dir, const std::string& name,
                       const std::string& url, const std::string& pin,
                       bool pin_is_tag, const vcpm::lockfile::model& lock,
                       const std::string& origin,
                       vcpm::lockfile::git_pin& evidence_out,
                       fs::path& consumed_out,
                       std::vector<std::string>& errors);

// Rewrite one root-relative pattern (dep coordinates) into project-root
// coordinates. Absolute entries pass through (law 2). The join is lexical:
// "../dep" / "src/*.cpp" = "../dep/src/*.cpp", no normalization — glob
// expansion and ninja edges keep the honest shape.
std::string rewrite_dep_pattern(const std::string& pattern,
                                const std::string& rel_prefix) {
    if (pattern.empty() || pattern[0] == '/') return pattern;
    if (rel_prefix.empty() || rel_prefix == ".") return pattern;
    return (fs::path(rel_prefix) / pattern).string();
}

// A package name -> a SAFE single directory component for the generated
// probe dir (<build>/generated/<pkg>/<header>). Every char outside
// [A-Za-z0-9._-] becomes '_', and an empty or all-dots name (".", "..")
// collapses to '_' — a generated dir name never path-traverses. Package
// names are manifest data; the generated PATH is vcpm's responsibility.
std::string sanitize_pkg_dir(const std::string& name) {
    auto safe = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    };
    std::string out;
    for (char c : name) out += safe(c) ? c : '_';
    if (out.empty()) return "_";
    bool all_dots = true;
    for (char c : out)
        if (c != '.') all_dots = false;
    if (all_dots) return "_";
    return out;
}

// A stack frame — the manifest path (the cycle guard's key) plus
// the package NAME (the provenance chains' vocabulary: "rootproj -> lib-a
// -> lib-core").
struct stack_entry {
    std::string path;
    std::string name;
};

struct path_dep_merger {
    vcpm::manifest::model* root;
    std::string root_dir;          // canonical root manifest directory
    std::string root_manifest_s;   // origin prefix for root-level complaints
    // Target-name claim ledger: name -> claiming manifest's package name.
    std::map<std::string, std::string> claimed_by;
    // Cycle guard: canonical manifest paths on the expansion stack.
    std::vector<stack_entry> stack;
    // Merged-set guard: canonical manifest paths already lowered (diamonds
    // merge once).
    std::set<std::string> visited;
    // Ambient lib names lowered from path deps, in merge order (deterministic:
    // dep maps are sorted). Injected into every app/test target's deps.
    std::vector<std::string> ambient_libs;
    // Fully-formed diagnostic lines. Origin lives IN the line (root manifest
    // for root-level complaints, the DEP's own manifest:line:col for schema
    // death) — printed verbatim, never double-prefixed.
    std::vector<std::string> errors;
    // Where the CMake bridge writes its resolved flags. Null at the
    // install/doctor sites (the bridge still BUILDS there — one law, no
    // drift — but the flags are consumed only where the graph is generated).
    std::map<std::string, vcpm::ninja::external_dep_flags>* ext_out = nullptr;
    // The transitive graph's context — the lock (the pin hierarchy's
    // middle law), the pins ledger (the evidence channel: nested git
    // resolutions ride the SAME vcpm.lock the root's do), and THE DIAMOND
    // LEDGER (one package name, one version — dep_graph.hpp's law).
    const vcpm::lockfile::model* lock = nullptr;
    std::map<std::string, vcpm::lockfile::git_pin>* pins_out = nullptr;
    vcpm::dep_graph::ledger ledger;
    // The platform identity — the dep manifests' when-blocks fold
    // under the ROOT's axis (merge_one, at merge time, ONE law).
    const platform_id* plat = nullptr;
    // The topology's evidence — package -> the dep keys it declares
    // (law 5), target -> its lowering package (law 1), dep key -> dep
    // manifest name (alias_: a key and the manifest's own name may differ —
    // registry forwarding's own habit).
    std::map<std::string, std::vector<std::string>> pkg_deps;
    std::map<std::string, std::string> target_pkg;
    std::map<std::string, std::string> alias_;
    // The inverse alias — package (manifest name) -> its first
    // cache name (the lock's namespace). The graph export keys by it.
    std::map<std::string, std::string> name_to_key_;
    // The consumed dirs — the fresh resolution's own directory (the
    // cache checkout online, the vendor dir offline). The converge path
    // rides it: the cache path would not exist offline.
    std::map<std::string, fs::path> resolved_dirs;

    void merge_one(const std::string& dep_dir_s, const std::string& dep_key) {
        std::error_code ec;
        const fs::path canon_dir = fs::canonical(dep_dir_s, ec);
        if (ec) {
            errors.push_back(root_manifest_s + ": error: path dep has no "
                                           "vcpm.json at \"" +
                             dep_dir_s + "\"");
            return;
        }
        const fs::path dep_manifest = canon_dir / "vcpm.json";
        const std::string manifest_s = dep_manifest.string();
        std::error_code mec;
        if (!fs::is_regular_file(dep_manifest, mec)) {
            errors.push_back(root_manifest_s + ": error: path dep has no "
                                           "vcpm.json at \"" +
                             dep_dir_s + "\"");
            return;
        }
        // THE CYCLE CHECK COMES FIRST — a revisit that is BOTH on
        // the active stack AND visited is a CYCLE (A -> B -> A), not a
        // diamond. The visited check alone would return silently at a cycle
        // revisit: a cycle is a cycle
        // wherever it is born.
        for (const auto& se : stack) {
            if (se.path != manifest_s) continue;
            // Cycle: name the chain, from the first visit onward.
            std::string chain;
            bool seen = false;
            for (const auto& entry : stack) {
                if (entry.path == manifest_s) seen = true;
                if (seen) {
                    if (!chain.empty()) chain += " -> ";
                    chain +=
                        fs::path(entry.path).parent_path().filename().string();
                }
            }
            chain +=
                " -> " + fs::path(manifest_s).parent_path().filename().string();
            errors.push_back(root_manifest_s + ": error: path-dep cycle: " +
                             chain);
            return;
        }
        if (visited.count(manifest_s)) return; // diamond: merged once
        visited.insert(manifest_s);
        stack.push_back({manifest_s, ""});

        std::ifstream in(dep_manifest, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        // The nested flag — a dep manifest REFERENCES the root's
        // registry table; its existence check is the merger's jurisdiction
        // (resolve_nested), not the parser's. NOT const — the
        // when-fold below mutates the dep manifest's targets in place.
        auto dvr = vcpm::manifest::validate(ss.str(), manifest_s, true);
        if (!dvr.ok) {
            // The dep's OWN schema died: the DEP's file:line:col is the
            // origin — total parser, honest provenance, no mystery.
            for (const auto& e : dvr.errors)
                errors.push_back(manifest_s + ":" + std::to_string(e.line) +
                                 ":" + std::to_string(e.col) + ": error: " +
                                 e.message);
            stack.pop_back();
            visited.erase(manifest_s);
            return;
        }
        // The frame's package name — the provenance chains' vocabulary.
        stack.back().name = dvr.manifest.name;

        // The alias law — the dep KEY and the dep manifest's own
        // name may differ (registry forwarding's habit); the topology's
        // edges translate through this map. The inverse rides too
        // (the graph export keys by cache name — the lock's namespace).
        if (!dep_key.empty()) {
            alias_[dep_key] = dvr.manifest.name;
            if (!name_to_key_.count(dvr.manifest.name))
                name_to_key_[dvr.manifest.name] = dep_key;
        }

        // THE WHEN-BLOCK FOLD ON DEP MANIFESTS — one law
        // (merge_when_blocks, the root's own fold), under the ROOT's
        // platform identity, AT MERGE TIME: the folded src then rides law 1's
        // coordinate rewrite like any other, the folded deps ride law 5
        // (path recursion / resolve_nested / the vcpkg channel), and the
        // block is CONSUMED below (the generate-time root fold must never
        // fold it twice — a second fold would double the src channel).
        merge_when_blocks(dvr.manifest, *plat);

        // Law 2: dep coordinates -> project-root coordinates.
        std::error_code rec;
        const std::string rel =
            fs::relative(canon_dir, fs::path(root_dir), rec).generic_string();
        const std::string prefix = rec ? std::string() : rel;

        // Law 1: only lib targets lower; their names must be unclaimed.
        for (const auto& t : dvr.manifest.targets) {
            if (t.type != "lib") continue;
            auto it = claimed_by.find(t.name);
            if (it != claimed_by.end()) {
                errors.push_back(root_manifest_s +
                                 ": error: target \"" + t.name +
                                 "\" is claimed by both \"" + it->second +
                                 "\" and \"" + dvr.manifest.name +
                                 "\" — one namespace, one truth");
                continue;
            }
            claimed_by[t.name] = dvr.manifest.name;
            // The target's lowering package — the topology's
            // grouping key (the ambient order sorts by it).
            target_pkg[t.name] = dvr.manifest.name;
            vcpm::manifest::target merged = t;
            // The block is CONSUMED — folded above, or honestly
            // non-matching; the generate-time root fold must never see it
            // again.
            merged.when.clear();
            for (auto& s : merged.src) s = rewrite_dep_pattern(s, prefix);
            for (auto& s : merged.include_dirs)
                s = rewrite_dep_pattern(s, prefix);
            for (auto& s : merged.public_include_dirs)
                s = rewrite_dep_pattern(s, prefix);
            // THE DEP'S GLOBAL DEFINES ride this lowered target's per-target
            // defines. In the dep's OWN manifest the top-level defines ride
            // EVERY target (the global channel); lowered into the root, the
            // global channel is the ROOT's — so the dep's defines must ride
            // its targets PER-TARGET. Without this, a dep whose headers are
            // define-gated (the laf "#if LAF_LINUX -> #include <map>" shape)
            // dies on the very first guarded include. Scoping is sacred:
            // these ride the DEP's targets ONLY — never the root's.
            for (const auto& d : dvr.manifest.defines)
                if (std::find(merged.defines.begin(), merged.defines.end(),
                              d) == merged.defines.end())
                    merged.defines.push_back(d);
            root->targets.push_back(std::move(merged));
            ambient_libs.push_back(t.name);
        }

        // Law 5: the dep's own deps. Path-kind ones recurse (transitive
        // consumption); git/registry ones ride the transitive resolver
        // (the root's own lowering law, at EVERY depth); vcpkg-channel ones
        // join the root's map, first-wins.
        for (const auto& kv : dvr.manifest.deps) {
            // The topology's edge — a dep that LOWERS (path/git/
            // registry) is a package edge: this package's targets precede
            // the dep's targets on the link line (the linker's
            // left-to-right law).
            if (kv.second.source_kind == "path" ||
                kv.second.source_kind == "git" ||
                kv.second.source_kind == "registry")
                pkg_deps[dvr.manifest.name].push_back(kv.first);
            if (kv.second.source_kind == "path") {
                std::error_code nec;
                const fs::path nested =
                    fs::path(canon_dir) / kv.second.source_path;
                const fs::path nested_canon = fs::canonical(nested, nec);
                if (nec) {
                    errors.push_back(manifest_s + ": error: path dep \"" +
                                     kv.first + "\" has no vcpm.json at \"" +
                                     kv.second.source_path + "\"");
                } else {
                    merge_one(nested_canon.string(), kv.first);
                }
                continue;
            }
            // THE TRANSITIVE GIT/REGISTRY DEMANDS — the recursion
            // the root's own resolve law extends to EVERY depth.
            if (kv.second.source_kind == "git" ||
                kv.second.source_kind == "registry") {
                resolve_nested(kv.first, kv.second, manifest_s);
                continue;
            }
            // THE VENDOR-LANE CARVE-OUT — prebuilt/sdk ride the ROOT's vendor
            // lane (resolve_prebuilt_deps / resolve_sdk_deps), never the
            // merger. A path dep's nested prebuilt/sdk is the root's business
            // (the root declares whatever prebufts the merged graph needs);
            // the merger skips it exactly as the root's own dep loop does.
            // Without this, a path dep that declares a prebuilt — the
            // laf-declares-skia shape — kills the merge "not yet resolvable"
            // before a single consumer source can compile.
            if (kv.second.source_kind == "sdk" ||
                kv.second.source_kind == "prebuilt")
                continue;
            if (!kv.second.source_kind.empty()) {
                errors.push_back(root_manifest_s + ": error: dep \"" + kv.first +
                                 "\" in " + manifest_s + ": source kind \"" +
                                 kv.second.source_kind +
                                 "\" is not yet resolvable");
                continue;
            }
            if (!root->deps.count(kv.first))
                root->deps[kv.first] = kv.second;
        }

        // THE DEP-PROBE RECORD — a path dep's own "probes" block rides the
        // merge as a recorded measurement demand. Resolution never writes
        // (the generation law): build.cpp's run_dep_probes measures it at
        // generate time, writes <build>/generated/<pkg>/<header>, and wires
        // the dir into every built-in target. Without this record, a dep
        // whose headers #include their generated config (the laf
        // base/config.h shape) dies "No such file" on EVERY lowered edge.
        // The record is per-package and merge-ordered (the visited set makes
        // merge_one run once per manifest — diamonds never double-record).
        if (dvr.manifest.has_probes) {
            vcpm::manifest::dep_probe dp;
            dp.pkg = sanitize_pkg_dir(dvr.manifest.name);
            dp.block = dvr.manifest.probes;
            root->dep_probes.push_back(std::move(dp));
        }

        stack.pop_back();
    }

    // THE TRANSITIVE GIT/REGISTRY DEMAND — the recursion the root's
    // own resolve law extends to EVERY depth. Registry kinds compose through
    // the ROOT's registry table (registries are root-level declarations — a
    // nested manifest may not invent one; a vcpkg-kind registry lowers to
    // the vcpkg channel, first-wins). Git kinds ride THE DIAMOND LEDGER:
    // fresh → clone through the SAME law as the root's + record; present →
    // converge / override / conflict. The cache checkout is then consumed as
    // a path dep — the ONE lowering law (the merger never knowing git was
    // ever a thing).
    void resolve_nested(const std::string& name,
                        const vcpm::manifest::dep_spec& spec,
                        const std::string& origin_manifest) {
        std::string url = spec.source_git;
        const std::string pin = spec.source_pin;
        const bool pin_is_tag = spec.source_pin_is_tag;
        if (spec.source_kind == "registry") {
            const auto rit = root->registries.find(spec.source_registry);
            if (rit == root->registries.end()) {
                errors.push_back(origin_manifest + ": error: dep \"" + name +
                                 "\": registry \"" + spec.source_registry +
                                 "\" is not declared (registries are"
                                 " root-level declarations)");
                return;
            }
            if (rit->second.kind == "vcpm-git") {
                // The composed-url law (the root's resolve law, verbatim).
                url = rstrip_trailing_slashes(rit->second.url) + "/" +
                      spec.source_package;
            } else {
                // vcpkg-kind registry: the vcpkg channel (first-wins, the
                // root map's own law).
                if (!root->deps.count(name))
                    root->deps[name] = vcpm::manifest::dep_spec{};
                return;
            }
        }
        // The name law (the cache directory's own law — the root's resolve
        // law, verbatim).
        if (name.find('/') != std::string::npos ||
            name.find('\\') != std::string::npos || name == "." ||
            name == "..") {
            errors.push_back(origin_manifest + ": error: git dep \"" + name +
                             "\": the name must be a single path component"
                             " (it names the cache directory)");
            return;
        }
        // THE CHAIN: the stack's package names + this dep (the provenance
        // law — the conflict's vocabulary).
        std::vector<std::string> chain;
        for (const auto& se : stack) chain.push_back(se.name);
        chain.push_back(name);

        if (!ledger.has(name)) {
            // Fresh: clone/checkout/evidence through the SAME law as the
            // root's git channel (clone_git_package — one law, every depth).
            vcpm::lockfile::git_pin evidence;
            fs::path consumed;
            std::vector<std::string> gerr;
            if (!clone_git_package(fs::path(root_dir), name, url, pin,
                                   pin_is_tag,
                                   lock ? *lock : vcpm::lockfile::model{},
                                   origin_manifest, evidence, consumed, gerr)) {
                for (auto& e : gerr) errors.push_back(e);
                return;
            }
            ledger.record(name, url, evidence.rev, pin, chain);
            // The evidence rides the SAME lock the root's do (the install
            // path's lock write is guarded by !git_pins.empty() — nested
            // pins flow in automatically).
            if (pins_out && !evidence.rev.empty()) (*pins_out)[name] = evidence;
            // The consumed dir — the converge path rides it (the
            // offline lane's vendor dir is NOT the cache path).
            resolved_dirs[name] = consumed;
            merge_one(consumed.string(), name);
            return;
        }
        // THE LEDGER: converge / override / conflict. The tag pin resolves
        // in the CACHE (the clone carries every tag — git's own words).
        vcpm::dep_graph::demand d;
        d.url = url;
        d.pin = pin;
        d.chain = chain;
        if (!pin.empty() && pin_is_tag) {
            d.pin_sha = resolve_tag_in_cache(name, pin);
            if (d.pin_sha.empty()) {
                errors.push_back(origin_manifest + ": error: dep \"" + name +
                                 "\": cannot resolve pin \"" + pin + "\" in \"" +
                                 url + "\"");
                return;
            }
        } else {
            d.pin_sha = pin; // a rev pin IS the sha; "" = unpinned
        }
        std::string cmsg;
        if (ledger.check(name, d, cmsg) == vcpm::dep_graph::verdict::conflict) {
            errors.push_back(root_manifest_s + ": error: " + cmsg);
            return;
        }
        // converge/override: the resolution stands — the merge rides the
        // dir the fresh resolution CONSUMED (the offline lane's
        // vendor dir is not the cache path; root-seeded packages fall back
        // to the cache — resolve_git_deps cloned them before the merge).
        const auto rd = resolved_dirs.find(name);
        merge_one(rd != resolved_dirs.end()
                      ? rd->second.string()
                      : (fs::path(root_dir) / ".dependencies" / "vcpm" / name)
                            .string(),
                  name);
    }

    // The tag resolver: a demanded tag in the CACHE. "" = unresolvable (the
    // honest death names the pin — the clone path's own words).
    std::string resolve_tag_in_cache(const std::string& name,
                                     const std::string& tag) {
        const std::string dir =
            (fs::path(root_dir) / ".dependencies" / "vcpm" / name).string();
        const auto r = capture("git -C '" + dir +
                               "' rev-parse --verify --quiet '" + tag +
                               "^{commit}'");
        return r.code == 0 ? trim(r.out) : std::string();
    }

    // THE CMAKE BRIDGE — a dep dir with CMakeLists.txt and NO
    // vcpm.json is a legacy black-box: cmake configures + builds + installs
    // it out-of-tree into .dependencies/ext-cmake/<pkg>/, and the INSTALLED
    // tree rides the compile+link edges. CMakeLists.txt is NEVER parsed —
    // cmake evaluates its own macros; the root build.ninja DAG never sees
    // the dep's internals (complete isolation, the spec's own words).
    //
    // The two consumption channels (the spec's own): pkg-config WHEN the
    // install tree emits a .pc (the dep's OWN flags ride verbatim — its
    // Cflags/Libs are the truth, not ours), static-archive DISCOVERY
    // otherwise (-I<install>/include + -L<install>/lib + one -l per lib*.a,
    // sorted — determinism is a law). A dep with NEITHER manifest never
    // reaches here (merge_one's old death stands).
    void bridge_one(const std::string& dep_dir_s, const std::string& pkg) {
        // THE PROBE LAW: cmake absent dies honestly naming the tool (the
        // --lint clang-tidy gate's own posture).
        if (!have_command("cmake")) {
            errors.push_back(root_manifest_s + ": error: cmake dep \"" + pkg +
                             "\" requires cmake on PATH (install it, or give"
                             " the dep a vcpm.json)");
            return;
        }
        const fs::path landing =
            fs::path(root_dir) / ".dependencies" / "ext-cmake" / pkg;
        const fs::path build_dir = landing / "build";
        const fs::path install_dir = landing / "install";
        std::error_code ec;
        fs::create_directories(build_dir, ec);
        if (ec) {
            errors.push_back(root_manifest_s + ": error: cannot create " +
                             build_dir.string());
            return;
        }
        // Configure: the install prefix + BUILD_TESTING=OFF (the spec's own
        // words). The cross compiler rides when the axis is live — a
        // cmake dep must honor the project's declared toolchain (the full
        // cflags/ldflags propagation is not yet wired;
        // the compiler pair is the load-bearing half TODAY).
        std::string cmd = "cmake -S '" + dep_dir_s + "' -B '" +
                          build_dir.string() + "' -DCMAKE_INSTALL_PREFIX='" +
                          install_dir.string() + "' -DBUILD_TESTING=OFF";
        if (g_target_axis) {
            if (!g_target.cxx.empty())
                cmd += " -DCMAKE_CXX_COMPILER='" + g_target.cxx + "'";
            if (!g_target.cc.empty())
                cmd += " -DCMAKE_C_COMPILER='" + g_target.cc + "'";
        }
        // capture_cmd APPENDS into its buffer — every stage gets a CLEAN
        // one (the stale-buffer trap: a reused buffer leaked the configure
        // log into the flags, and the flags into the graph — the graph pin
        // caught it, the ninja parse error was the messenger).
        std::string out;
        if (capture_cmd(cmd, out) != 0) {
            // THE DEBUG GOLD: the captured cmake log rides the diagnostic
            // verbatim — a configure failure without its log is a mystery.
            errors.push_back(root_manifest_s + ": error: cmake configure"
                             " failed for dep \"" + pkg + "\":\n" +
                             trim(out));
            return;
        }
        out.clear();
        if (capture_cmd("cmake --build '" + build_dir.string() + "'",
                        out) != 0) {
            errors.push_back(root_manifest_s + ": error: cmake build failed"
                             " for dep \"" + pkg + "\":\n" + trim(out));
            return;
        }
        out.clear();
        if (capture_cmd("cmake --install '" + build_dir.string() + "'",
                        out) != 0) {
            errors.push_back(root_manifest_s + ": error: cmake install"
                             " failed for dep \"" + pkg + "\":\n" +
                             trim(out));
            return;
        }

        // THE CONSUMPTION CHANNELS. First: pkg-config, when the install tree
        // emits a .pc — <pkg>.pc by name, else the SOLE .pc under
        // lib/pkgconfig (ambiguity dies honestly, never a coin flip).
        const fs::path pc_dir = install_dir / "lib" / "pkgconfig";
        std::string pc_name;
        if (fs::is_regular_file(pc_dir / (pkg + ".pc"), ec)) {
            pc_name = pkg;
        } else {
            std::vector<std::string> pcs;
            for (const auto& e : fs::directory_iterator(pc_dir, ec))
                if (e.path().extension() == ".pc")
                    pcs.push_back(e.path().stem().string());
            if (pcs.size() == 1) {
                pc_name = pcs[0];
            } else if (pcs.size() > 1) {
                std::string list;
                for (const auto& p : pcs) {
                    if (!list.empty()) list += ", ";
                    list += p;
                }
                errors.push_back(root_manifest_s + ": error: cmake dep \"" +
                                 pkg + "\" installed ambiguous pkg-config"
                                 " files (" + list + "); expected \"" +
                                 pkg + ".pc\" or exactly one");
                return;
            }
        }
        if (!pc_name.empty()) {
            const std::string base = "PKG_CONFIG_PATH='" + pc_dir.string() +
                                     "' pkg-config ";
            vcpm::ninja::external_dep_flags flags;
            out.clear();
            if (capture_cmd(base + "--cflags '" + pc_name + "'", out) != 0) {
                errors.push_back(root_manifest_s + ": error: pkg-config"
                                 " cannot resolve bridged dep \"" + pkg +
                                 "\": " + trim(out));
                return;
            }
            flags.cflags = trim(out);
            out.clear();
            if (capture_cmd(base + "--libs '" + pc_name + "'", out) != 0) {
                errors.push_back(root_manifest_s + ": error: pkg-config"
                                 " cannot resolve bridged dep \"" + pkg +
                                 "\": " + trim(out));
                return;
            }
            flags.libs = trim(out);
            if (ext_out) (*ext_out)[pkg] = std::move(flags);
            return;
        }
        // Second: static-archive discovery (the spec's own fallback). The
        // install lib dir yields -L once + one -l per lib*.a, sorted. Shared
        // libraries and header-only installs die honestly — their
        // consumption (rpath / include-only) is not yet wired.
        vcpm::ninja::external_dep_flags flags;
        flags.cflags = "-I" + (install_dir / "include").string();
        std::vector<std::string> libs;
        for (const auto& e : fs::directory_iterator(install_dir / "lib", ec)) {
            const std::string fn = e.path().filename().string();
            if (fn.size() >= 6 && fn.compare(0, 3, "lib") == 0 &&
                fn.compare(fn.size() - 2, 2, ".a") == 0)
                libs.push_back(fn.substr(3, fn.size() - 5));
        }
        if (libs.empty()) {
            errors.push_back(root_manifest_s + ": error: cmake dep \"" + pkg +
                             "\" installed no static archive under " +
                             (install_dir / "lib").string() +
                             " (shared/header-only consumption is not"
                             " yet supported)");
            return;
        }
        std::sort(libs.begin(), libs.end()); // determinism is a law
        flags.libs = "-L" + (install_dir / "lib").string();
        for (const auto& l : libs) flags.libs += " -l" + l;
        if (ext_out) (*ext_out)[pkg] = std::move(flags);
    }
};

std::string rstrip_trailing_slashes(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

// THE TRANSITIVE RESOLUTION LAW — clone/checkout/evidence ONE git
// package through the SAME code path the root's git channel rides: the pin
// hierarchy (manifest rev > lock > local truth), the lock url cross-check,
// the offline lane, the name law. `consumed` receives the directory to
// consume (the cache checkout, or the vendored dir offline); `evidence`
// receives the git pin evidence (EMPTY offline — the vendored bytes ARE the
// truth, never a fabricated pin). The merger's nested demands ride this one
// law (one lowering law, every depth).
bool clone_git_package(const fs::path& root_dir, const std::string& name,
                       const std::string& url, const std::string& pin,
                       bool pin_is_tag, const vcpm::lockfile::model& lock,
                       const std::string& origin,
                       vcpm::lockfile::git_pin& evidence_out,
                       fs::path& consumed_out,
                       std::vector<std::string>& errors) {
    std::error_code ec;
    const fs::path git_dir = root_dir / ".dependencies" / "vcpm";

    // The sacred clean law, enforced at the point of the WRITE: the clone
    // target is ONE path component below .dependencies/vcpm/ — a dep name
    // carrying separators cannot escape the cache.
    if (name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos || name == "." ||
        name == "..") {
        errors.push_back(origin + ": error: git dep \"" + name +
                         "\": the name must be a single path component "
                         "(it names the cache directory)");
        return false;
    }

    const fs::path dest = git_dir / name;

    // The lock cross-check: a url contradiction dies naming both.
    const auto lit = lock.git.find(name);
    if (lit != lock.git.end() && lit->second.url != url) {
        errors.push_back(origin + ": error: git dep \"" + name +
                         "\": the lock pins \"" + lit->second.url +
                         "\" but the manifest declares \"" + url +
                         "\" — one dep, one truth");
        return false;
    }

    // THE OFFLINE LANE — the vendored copy IS the truth: no
    // git, no network, no clones. <vendor-dir>/<name>/ is consumed IN
    // PLACE (the SAME lowering law: path-kind, merger-transparent). The
    // lock's url cross-check above still runs; the lock's rev is
    // unverifiable without git — the vendored bytes are the evidence,
    // never a fabricated pin (evidence stays EMPTY: the install path's
    // lock write is guarded by !git_pins.empty(), so the existing lock
    // survives honest offline runs).
    if (g_offline) {
        if (g_vendor_dir.empty()) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": --offline forbids clones; pass"
                             " --vendor-dir <dir> holding the"
                             " pre-fetched source");
            return false;
        }
        const fs::path vendor_src = fs::path(g_vendor_dir) / name;
        std::error_code vec;
        if (!fs::is_directory(vendor_src, vec)) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": not vendored — \"" +
                             vendor_src.string() +
                             "\" is missing (--offline resolves from"
                             " --vendor-dir only)");
            return false;
        }
        consumed_out = vendor_src;
        return true;
    }

    // The pin hierarchy: manifest rev > lock > local truth.
    std::string want; // the commit we demand; "" = local HEAD is truth
    if (!pin.empty() && !pin_is_tag) {
        want = pin; // LAW a: an explicit rev beats the lock
    } else if (lit != lock.git.end()) {
        want = lit->second.rev; // LAW b: the lock holds across moved tags
    } else if (!pin.empty()) {
        want = pin; // LAW c: the tag resolves in the cache, locally
    }

    // The checkout: clone if missing; a non-repo is honest death.
    const bool is_repo = fs::is_directory(dest / ".git", ec);
    ec.clear();
    const bool exists = fs::exists(dest, ec);
    if (!is_repo) {
        if (exists) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": cached checkout \"" + dest.string() +
                             "\" is not a git repository");
            return false;
        }
        std::error_code cec;
        fs::create_directories(git_dir, cec);
        if (cec) {
            errors.push_back(origin + ": error: cannot create " +
                             git_dir.string() + ": " + cec.message());
            return false;
        }
        const auto cr = capture("git clone --quiet '" + url + "' '" +
                                dest.string() + "'");
        if (cr.code != 0) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": cannot clone \"" + url + "\"");
            const std::string words = trim(cr.out);
            if (!words.empty()) errors.push_back("git: " + words);
            return false;
        }
    }

    // Resolve the demanded commit: offline first, fetch only on failure.
    // A pin is an ASK for more than the cache holds; an unpinned manifest
    // asks for nothing — the cache IS the truth (law c).
    if (!want.empty()) {
        const auto chk = capture("git -C '" + dest.string() +
                                 "' rev-parse --verify --quiet '" + want +
                                 "^{commit}'");
        if (chk.code != 0) {
            // The cache lacks it: fetch from origin, then ask once more.
            capture("git -C '" + dest.string() + "' fetch --quiet origin");
            const auto retry = capture("git -C '" + dest.string() +
                                       "' rev-parse --verify --quiet '" +
                                       want + "^{commit}'");
            if (retry.code != 0) {
                errors.push_back(origin + ": error: git dep \"" + name +
                                 "\": cannot resolve pin \"" + want +
                                 "\" in \"" + url + "\"");
                return false;
            }
        }
        const auto co = capture("git -C '" + dest.string() +
                                "' checkout --force --quiet '" + want +
                                "'");
        if (co.code != 0) {
            errors.push_back(origin + ": error: git dep \"" + name +
                             "\": cannot check out \"" + want + "\"");
            const std::string words = trim(co.out);
            if (!words.empty()) errors.push_back("git: " + words);
            return false;
        }
    }

    // The evidence: HEAD, verbatim. An unborn HEAD (an empty remote) dies
    // with git's own words.
    const auto ev = capture("git -C '" + dest.string() + "' rev-parse HEAD");
    if (ev.code != 0) {
        errors.push_back(origin + ": error: git dep \"" + name + "\": \"" +
                         dest.string() + "\" holds no HEAD evidence");
        const std::string words = trim(ev.out);
        if (!words.empty()) errors.push_back("git: " + words);
        return false;
    }
    evidence_out.url = url;
    evidence_out.rev = trim(ev.out);
    if (evidence_out.rev.empty()) {
        errors.push_back(origin + ": error: git dep \"" + name +
                         "\": git produced no HEAD evidence");
        return false;
    }
    consumed_out = dest;
    return true;
}

} // namespace

// Resolve the axis: flag beats env; no flag and no env = the native build
// (native behavior, unchanged). On success the profile is live in the globals;
// on failure a diagnostic is already on stderr and the caller returns 1.
bool resolve_target_axis(std::vector<std::string>& args) {
    std::string spec;
    const auto state = take_target_flag(args, spec);
    if (state == target_flag_state::malformed) return false;
    if (state == target_flag_state::absent) {
        const char* env = std::getenv("VCPM_TARGET");
        if (env == nullptr || *env == '\0') return true; // native: unchanged
        spec = env;
    }

    vcpm::toolchains::profile prof;
    if (spec.find('/') != std::string::npos ||
        (!spec.empty() && spec.front() == '.')) {
        // PATH form — the plugin path_form law (an entry carrying '/' or
        // starting with '.' is a path): the file must EXIST or the axis
        // dies naming it.
        std::error_code ec;
        if (!fs::is_regular_file(spec, ec)) {
            std::fprintf(stderr, "vcpm: error: toolchain file not found: %s\n",
                         spec.c_str());
            return false;
        }
        std::ifstream in(spec, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        const auto pr = vcpm::toolchains::parse_profile_text(text, spec);
        if (!pr.ok) {
            print_diagnostics(spec, pr.errors);
            return false;
        }
        prof = pr.prof;
    } else if (!vcpm::toolchains::lookup_builtin(spec, prof)) {
        std::string names;
        for (const auto& n : vcpm::toolchains::builtin_triple_names()) {
            if (!names.empty()) names += ", ";
            names += n;
        }
        std::fprintf(stderr,
                     "vcpm: error: unknown --target \"%s\" (builtin triples:"
                     " %s; or a path to a toolchain JSON)\n",
                     spec.c_str(), names.c_str());
        return false;
    }

    // A name is a promise, PATH is the judge: every declared compiler must
    // exist on PATH, or the axis dies naming the missing command. cxx is
    // probed first — vcpm is a C++ builder; cc and ar follow.
    for (const std::string* cmd : {&prof.cxx, &prof.cc, &prof.ar}) {
        if (cmd->empty()) continue;
        std::string out;
        if (capture_cmd("command -v '" + *cmd + "'", out) != 0) {
            std::fprintf(stderr,
                         "vcpm: error: --target \"%s\": compiler not found "
                         "on PATH: %s (install it, or point --target at a "
                         "toolchain JSON whose compilers exist)\n",
                         spec.c_str(), cmd->c_str());
            return false;
        }
    }

    g_target_axis = true;
    g_target = std::move(prof);
    // The axis relocates the tree — native and cross incremental
    // caches then live in sibling directories and can never clobber. (The
    // triple shape is parse-validated: single path component, no escapes.)
    g_build_prefix = ".build/" + g_target.triple;
    return true;
}

// The baseline probe. vcpkg's manifest mode rejects EVERY version
// constraint — `version>=` keys AND `overrides` alike — without a
// builtin-baseline. The honest
// source of a baseline is the registry's OWN head: `git -C "$VCPKG_ROOT"
// rev-parse HEAD` — a runtime probe, never a hardcoded sha (the
// nothing-hardcoded law). TOTAL: unset, empty, or unprobeable registry -> ""
// (empty string), and pinning degrades to permissive resolution with an
// honest note. No throws, no luck.
std::string probe_registry_baseline() {
    const char* root = std::getenv("VCPKG_ROOT");
    if (root == nullptr || *root == '\0') return "";
    std::string out;
    if (capture_cmd("git -C '" + std::string(root) + "' rev-parse HEAD",
                    out) != 0)
        return "";
    return trim(out);
}

// ${triplet} — the include-path variable. A manifest writes
// .dependencies/installed/${triplet}/include/... and the build substitutes
// the one installed triplet directory — the SAME value the libs-form -I
// synthesis rides (resolve_external_deps), so the two can never drift.
// Honest death: ${triplet} with no installed triplet (it implies deps are
// installed — run `vcpm install`) or with more than one (ambiguous) is
// named, never guessed. A manifest that never writes ${triplet} is a
// no-op: no scan, no demand, no noise. The emitter only ever sees plain
// paths — the variable dies here, at resolution.
bool expand_triplet_vars(vcpm::manifest::model& m,
                         const std::string& root_s) {
    bool uses = false;
    for (const auto& t : m.targets) {
        for (const auto& d : t.include_dirs)
            if (d.find("${triplet}") != std::string::npos) {
                uses = true;
                break;
            }
        if (!uses)
            for (const auto& d : t.public_include_dirs)
                if (d.find("${triplet}") != std::string::npos) {
                    uses = true;
                    break;
                }
        if (uses) break;
    }
    if (!uses) return true; // no ${triplet} anywhere — stay out of the way

    const std::string installed_s =
        (fs::path(root_s) / ".dependencies" / "installed").string();
    const std::vector<std::string> triplets = scan_triplets(installed_s);
    if (triplets.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: includeDirs reference ${triplet} but no "
                     "triplet is installed; run `vcpm install` first\n");
        return false;
    }
    if (triplets.size() > 1) {
        std::fprintf(stderr,
                     "vcpm: error: ${triplet} is ambiguous: found %zu "
                     "triplets under .dependencies/installed/; expected "
                     "exactly one\n",
                     triplets.size());
        return false;
    }
    const std::string& triplet = triplets[0];
    auto expand = [&triplet](std::vector<std::string>& dirs) {
        for (auto& d : dirs) {
            size_t pos = 0;
            while ((pos = d.find("${triplet}", pos)) != std::string::npos) {
                d.replace(pos, 10, triplet); // strlen("${triplet}")
                pos += triplet.size();
            }
        }
    };
    for (auto& t : m.targets) {
        expand(t.include_dirs);
        expand(t.public_include_dirs);
    }
    return true;
}

// Link flags come from pkg-config, not filename archaeology. Every
// top-level dep with a string spec is queried (--cflags, --libs) with
// PKG_CONFIG_PATH pointed at .dependencies/installed/<triplet>/lib/pkgconfig.
// That yields exact transitive link order, system libs, and -D defines for
// free — the 80% trap (dumping include/lib dirs blind) dies here.
// An exception, declared in the manifest, never guessed: a dep whose value is
// { "libs": [...] } ships no .pc anywhere (yoga's shape). The resolver
// synthesizes -I<include>/-L<lib>/-l<name> from the vcpkg layout PROTOCOL —
// documented triplet layout, declaration order preserved (link order is
// semantic) — and never consults pkg-config for it.
bool resolve_external_deps(
    const std::string& origin, const std::string& root_s,
    const std::map<std::string, vcpm::manifest::dep_spec>& deps,
    std::map<std::string, vcpm::ninja::external_dep_flags>& out) {
    // The pkg-config requirement is lazy: a libs-form-only project never
    // needs it (channel independence, pinned by the poison spy in the tests).
    const bool need_pkg_config = std::any_of(
        deps.begin(), deps.end(),
        [](const auto& kv) { return kv.second.libs.empty(); });
    if (need_pkg_config && !have_command("pkg-config")) {
        std::fputs("vcpm: error: pkg-config not found on PATH\n", stderr);
        return false;
    }
    // THE SYSTEM-DEPS LANE — the distro's own channel: no triplet
    // scan, no .dependencies/ demand, no PKG_CONFIG_PATH override. The
    // PKG_CONFIG env var (the packager cross-sysroot law) names the binary;
    // its absence falls back to PATH's pkg-config. Every string-spec dep
    // resolves against host pkg-config or dies naming the dep (fail fast —
    // the spec's clear missing-library diagnostic). The libs-form is the
    // vcpkg channel's (triplet-layout synthesis): under --system-deps it
    // dies naming the member — a silent ignore is a lie.
    if (g_system_deps) {
        const char* pc_env = std::getenv("PKG_CONFIG");
        const std::string pc =
            (pc_env && *pc_env != '\0') ? pc_env : "pkg-config";
        if (need_pkg_config && !have_command(pc)) {
            std::fprintf(stderr,
                         "vcpm: error: %s not found (PKG_CONFIG / PATH)\n",
                         pc.c_str());
            return false;
        }
        for (const auto& kv : deps) {
            if (!kv.second.libs.empty()) {
                std::fprintf(stderr,
                             "%s: error: dep \"%s\": libs-form requires the"
                             " vcpkg channel (triplet layout); --system-deps"
                             " resolves string specs against host pkg-config"
                             "\n",
                             origin.c_str(), kv.first.c_str());
                return false;
            }
            std::string captured;
            if (capture_cmd(pc + " --cflags '" + kv.first + "'",
                            captured) != 0) {
                std::fprintf(stderr,
                             "%s: error: pkg-config cannot resolve dep"
                             " \"%s\" (system channel): %s\n",
                             origin.c_str(), kv.first.c_str(),
                             trim(captured).c_str());
                return false;
            }
            vcpm::ninja::external_dep_flags flags;
            flags.cflags = trim(captured);
            captured.clear();
            if (capture_cmd(pc + " --libs '" + kv.first + "'",
                            captured) != 0) {
                std::fprintf(stderr,
                             "%s: error: pkg-config cannot resolve dep"
                             " \"%s\" (system channel): %s\n",
                             origin.c_str(), kv.first.c_str(),
                             trim(captured).c_str());
                return false;
            }
            flags.libs = trim(captured);
            out[kv.first] = std::move(flags);
        }
        return true;
    }
    const std::string installed_s =
        (fs::path(root_s) / ".dependencies" / "installed").string();
    const std::vector<std::string> triplets = scan_triplets(installed_s);
    if (triplets.empty()) {
        std::fprintf(stderr,
                     "%s: error: manifest declares deps but nothing is "
                     "installed; run `vcpm install` first\n",
                     origin.c_str());
        return false;
    }
    if (triplets.size() > 1) {
        std::fprintf(stderr,
                     "%s: error: found %zu triplets under "
                     ".dependencies/installed/; expected exactly one\n",
                     origin.c_str(), triplets.size());
        return false;
    }
    const std::string pc_path =
        (fs::path(installed_s) / triplets[0] / "lib" / "pkgconfig").string();
    const std::string base = "PKG_CONFIG_PATH='" + pc_path + "' pkg-config ";
    for (const auto& kv : deps) {
        vcpm::ninja::external_dep_flags flags;
        if (!kv.second.libs.empty()) {
            // The no-pkg-config channel: synthesize from the documented vcpkg
            // triplet layout (include/, lib/), declaration order preserved.
            flags.cflags = "-I" +
                (fs::path(installed_s) / triplets[0] / "include").string();
            flags.libs = "-L" +
                (fs::path(installed_s) / triplets[0] / "lib").string();
            for (const auto& lib : kv.second.libs) flags.libs += " -l" + lib;
            out[kv.first] = std::move(flags);
            continue;
        }
        std::string captured;
        if (capture_cmd(base + "--cflags " + kv.first, captured) != 0) {
            std::fprintf(stderr,
                         "%s: error: pkg-config cannot resolve dep \"%s\": %s\n",
                         origin.c_str(), kv.first.c_str(),
                         trim(captured).c_str());
            return false;
        }
        flags.cflags = trim(captured);
        captured.clear();
        if (capture_cmd(base + "--libs " + kv.first, captured) != 0) {
            std::fprintf(stderr,
                         "%s: error: pkg-config cannot resolve dep \"%s\": %s\n",
                         origin.c_str(), kv.first.c_str(),
                         trim(captured).c_str());
            return false;
        }
        flags.libs = trim(captured);
        out[kv.first] = std::move(flags);
    }
    return true;
}

// --- The vendor SDK locator channel ---------------------------
//
// THE CONSUMPTION LAW (the path-dep law's twin): sdk-kind deps are
// CONSUMED here — erased from the dep map once resolved, so the vcpkg
// channel never sees them (channel independence: an SDK-only project never
// touches pkg-config, never demands .dependencies/). Each locator resolves
// by the drawn law: the env list is probed IN ORDER (the first var set with
// a non-empty value defines the root); <root>/<includeSubpath> rides the
// include path; <root>/<libSubpath> rides the link search path; libsPosix
// becomes -l flags in declaration order (link order is semantic). The host
// OS selects the pair TODAY — the target-axis-aware selection is a future
// failing test's job. TWO LANES — the
// PER-TARGET lane resolves a target's sdk_dep_names into ITS OWN flags (the
// emitter rides them on this target's edges only); the GLOBAL lane keeps the
// bake for sdk deps bound only at top level (they ride every target
// through ext_deps). One resolver, two lanes, zero new ninja machinery.
bool resolve_sdk_deps(
    vcpm::manifest::model& m,
    std::map<std::string, vcpm::ninja::external_dep_flags>& out,
    const std::string& project_root) {
    // THE OS-SELECTION LAW : the platform's OWN words select the
    // lib pair — current_platform_identity() IS the axis profile when the
    // axis is live, the host's own words otherwise. Windows identity takes
    // libs_windows; every other identity takes libs_posix.
    const platform_id plat = current_platform_identity();

    // The resolved config feeds the sdk lane — a config entry whose
    // env var matches a locator's env list supplies the SDK root (env >
    // .vcpmrc > default; the 3-arg resolve NEVER prompts, NEVER blocks:
    // CI-safe by construction). cfg_by_env maps env var name -> resolved
    // value; the locator's env law consults it BEFORE the raw getenv (a
    // declared var resolves through the config channel; an undeclared one
    // still rides the process env — backward compat, the law unchanged).
    std::map<std::string, std::string> cfg_by_env;
    {
        const auto cfg = vcpm::config::resolve(
                m.config, (fs::path(project_root) / ".vcpmrc").string(),
                env_get);
        std::map<std::string, std::string> by_key;
        for (const auto& v : cfg.values) by_key[v.key] = v.value;
        for (const auto& [key, entry] : m.config) {
            auto it = by_key.find(key);
            if (it != by_key.end() && !it->second.empty())
                cfg_by_env[entry.env] = it->second;
        }
    }
    // One locator → its flags, by the drawn law. Deaths die honestly, never
    // silently (the reference law and the env law, unchanged).
    auto resolve_one = [&](const std::string& name,
                           vcpm::ninja::external_dep_flags& flags) -> bool {
        const auto lit = m.sdks.find(name);
        if (lit == m.sdks.end()) {
            // Parse's reference sweep died here already; reaching this point
            // means a fold bypassed it (the when-block channel) — die
            // honestly, never silently.
            std::fprintf(stderr,
                         "vcpm: error: dep \"%s\": value \"sdk\" references"
                         " SDK \"%s\", which is not declared in \"sdks\"\n",
                         name.c_str(), name.c_str());
            return false;
        }
        const vcpm::manifest::sdk_spec& locator = lit->second;
        // THE ENV LAW : the first var in declaration order
        // that resolves defines the SDK root. The CONFIG channel comes first
        // (a config entry declaring this var supplies its resolved value —
        // env > .vcpmrc > default); the raw process env is the
        // backward-compatible fallback (an undeclared var, or a config that
        // resolved nothing). An empty value is not a root.
        std::string root;
        for (const auto& var : locator.env) {
            auto cit = cfg_by_env.find(var);
            if (cit != cfg_by_env.end() && !cit->second.empty()) {
                root = cit->second;
                break;
            }
            const char* val = std::getenv(var.c_str());
            if (val && *val != '\0') {
                root = val;
                break;
            }
        }
        if (root.empty() && !locator.pkg_config_fallback.empty()) {
            // THE FALLBACK LAW : env unset → the pkg-config channel.
            // The locator's pkgConfigFallback IS the pkg-config package name
            // (a string — explicit provenance). The
            // flags ride the SAME external_dep_flags the root lane fills: one
            // resolver, two channels, zero new ninja machinery.
            const std::string pkg = locator.pkg_config_fallback;
            if (!have_command("pkg-config")) {
                std::fprintf(stderr,
                             "vcpm: error: sdk \"%s\": env vars unset and"
                             " pkg-config not on PATH (fallback name"
                             " \"%s\")\n",
                             name.c_str(), pkg.c_str());
                return false;
            }
            std::string out_cflags, out_libs;
            // capture_cmd APPENDS to out (its contract — the platform probe
            // relies on it); two queries, two strings, or the second one
            // inherits the first's bytes and a newline splits the ninja line.
            if (capture_cmd("pkg-config --cflags '" + pkg + "'",
                            out_cflags) != 0) {
                std::fprintf(stderr,
                             "vcpm: error: sdk \"%s\": pkg-config --cflags"
                             " query failed for \"%s\" (env vars unset;"
                             " fallback name \"%s\")\n",
                             name.c_str(), pkg.c_str(), pkg.c_str());
                return false;
            }
            flags.cflags = trim(out_cflags);
            if (capture_cmd("pkg-config --libs '" + pkg + "'", out_libs) != 0) {
                std::fprintf(stderr,
                             "vcpm: error: sdk \"%s\": pkg-config --libs"
                             " query failed for \"%s\"\n",
                             name.c_str(), pkg.c_str());
                return false;
            }
            flags.libs = trim(out_libs);
            return true;
        }
        if (root.empty()) {
            std::string tried;
            for (const auto& var : locator.env) {
                if (!tried.empty()) tried += ", ";
                tried += var;
            }
            std::fprintf(stderr,
                         "vcpm: error: sdk \"%s\": no SDK root found"
                         " (env vars tried: %s)\n",
                         name.c_str(),
                         tried.empty() ? "<none declared>" : tried.c_str());
            return false;
        }
        if (!locator.include_subpath.empty())
            flags.cflags =
                "-I" + (fs::path(root) / locator.include_subpath).string();
        std::string libs;
        if (!locator.lib_subpath.empty())
            libs = "-L" + (fs::path(root) / locator.lib_subpath).string();
        // THE OS-SELECTION LAW : the pair selection by the
        // platform's own words — windows identity takes the windows pair.
        const std::vector<std::string>& pair =
            (plat.os == "windows") ? locator.libs_windows : locator.libs_posix;
        for (const auto& lib : pair) libs += " -l" + lib;
        // A lib-only locator yields " -lfakesdk" (leading space); normalize —
        // flags ride as clean tokens in every lane.
        if (!libs.empty() && libs[0] == ' ') libs.erase(0, 1);
        if (!libs.empty()) flags.libs = libs;
        return true;
    };
    // THE PREBUILT RESOLVER — the SAME flag shape as the SDK lane's
    // (includeSubpath → -I, libSubpath → -L, libsPosix/libsWindows → -l by
    // the OS-selection law). THE ROOT LAW: envOverride names the env
    // var — a SET non-empty value IS the root (the local-build bypass);
    // unset falls to the extraction root (prebuilt_root_dir — the single
    // source of truth: the install lane and this lane must agree on the
    // path, or the build reads a root nobody wrote).
    auto resolve_prebuilt_one = [&](const std::string& name,
                                    vcpm::ninja::external_dep_flags& flags)
        -> bool {
        const auto dit = m.deps.find(name);
        if (dit == m.deps.end() || dit->second.source_kind != "prebuilt") {
            std::fprintf(stderr,
                         "vcpm: error: dep \"%s\": not a prebuilt dep (the "
                         "vendor lane's prebuilt channel)\n",
                         name.c_str());
            return false;
        }
        const vcpm::manifest::dep_spec& spec = dit->second;
        std::string root;
        if (!spec.prebuilt_env_override.empty()) {
            const char* val =
                std::getenv(spec.prebuilt_env_override.c_str());
            if (val && *val != '\0') root = val;
        }
        if (root.empty())
            root = vcpm::prebuilt::prebuilt_root_dir(
                (fs::path(project_root) / ".dependencies").string(), name,
                spec.prebuilt_version, plat.triple);
        if (!spec.prebuilt_include_subpath.empty())
            flags.cflags =
                "-I" + (fs::path(root) / spec.prebuilt_include_subpath)
                           .string();
        std::string libs;
        if (!spec.prebuilt_lib_subpath.empty())
            libs = "-L" + (fs::path(root) / spec.prebuilt_lib_subpath)
                             .string();
        const std::vector<std::string>& pair =
            (plat.os == "windows") ? spec.prebuilt_libs_windows
                                   : spec.prebuilt_libs_posix;
        for (const auto& lib : pair) libs += " -l" + lib;
        if (!libs.empty() && libs[0] == ' ') libs.erase(0, 1);
        if (!libs.empty()) flags.libs = libs;
        return true;
    };
    // THE DISPATCH: sdk-kind rides the locator law; prebuilt-kind rides the
    // prebuilt resolver. One lane, two channels (the law extended).
    auto resolve_any = [&](const std::string& name,
                           vcpm::ninja::external_dep_flags& flags) -> bool {
        const auto dit = m.deps.find(name);
        if (dit != m.deps.end() && dit->second.source_kind == "prebuilt")
            return resolve_prebuilt_one(name, flags);
        return resolve_one(name, flags);
    };
    bool ok = true;
    // THE PER-TARGET LANE : the target's sdk_dep_names resolve into
    // ITS OWN flags — the emitter rides them on this target's edges only. A
    // target declaring no SDK deps rides none (the selectivity law).
    for (auto& tgt : m.targets) {
        for (const auto& name : tgt.sdk_dep_names) {
            vcpm::ninja::external_dep_flags flags;
            if (!resolve_any(name, flags)) {
                ok = false;
                continue;
            }
            if (!flags.cflags.empty()) {
                if (!tgt.sdk_cppflags.empty()) tgt.sdk_cppflags += " ";
                tgt.sdk_cppflags += flags.cflags;
            }
            if (!flags.libs.empty()) {
                if (!tgt.sdk_libs.empty()) tgt.sdk_libs += " ";
                tgt.sdk_libs += flags.libs;
            }
        }
    }
    // THE CONSUMPTION LAW: per-target-bound sdk deps are erased from the dep
    // map once resolved — the vcpkg channel never sees them.
    for (auto& tgt : m.targets)
        for (const auto& name : tgt.sdk_dep_names) m.deps.erase(name);
    // THE GLOBAL LANE: sdk deps bound ONLY at top level
    // keep the old bake — they ride every target through ext_deps.
    // the prebuilt kind rides the same bake (top-level-only bindings).
    std::vector<std::string> names;
    for (const auto& kv : m.deps)
        if (kv.second.source_kind == "sdk" ||
            kv.second.source_kind == "prebuilt")
            names.push_back(kv.first);
    for (const auto& name : names) {
        vcpm::ninja::external_dep_flags flags;
        if (!resolve_any(name, flags)) {
            ok = false;
            continue;
        }
        out[name] = std::move(flags);
        m.deps.erase(name);
    }
    return ok;
}

// --- The plugin orchestration, shared by build / doctor / install -----
//
// The block that used to live inline in execute(): resolve the plugins with ≥1
// target binding, invoke one-per-plugin-type-target (target-name sorted —
// determinism is a law), validate every response against the closed wire
// protocol, and collect honest diagnostics. required_tools probing is NOT
// here: that is a BUILD-PATH gate (execute only).
// `ext_deps` feeds the payload's dep-flag context; build passes the resolved
// flags, doctor/install pass an empty map (nothing is resolved pre-install —
// the honest view, not a fabricated one).
plugin_orchestration resolve_plugins(
    const vcpm::manifest::model& m, const std::string& root_s,
    const std::map<std::string, vcpm::ninja::external_dep_flags>& ext_deps) {
    plugin_orchestration result;
    std::vector<std::string> bound_names;
    for (const auto& decl : m.plugins) {
        bool bound = false;
        for (const auto& tgt : m.targets)
            if (tgt.type == decl.name) {
                bound = true;
                break;
            }
        if (bound) bound_names.push_back(decl.name);
    }
    std::sort(bound_names.begin(), bound_names.end());
    std::map<std::string, std::string> exe_by_name;
    for (const auto& decl : m.plugins) {
        if (std::find(bound_names.begin(), bound_names.end(), decl.name) ==
            bound_names.end())
            continue; // unbound plugins are never resolved, never invoked
        const auto res = vcpm::plugins::resolve_decl(decl, root_s);
        if (!res.ok) {
            result.errors.push_back(res.error);
            continue;
        }
        exe_by_name[decl.name] = res.path;
    }
    const std::string project_root =
        fs::absolute(fs::path(root_s)).lexically_normal().string();
    const std::string build_dir =
        fs::absolute(fs::path(root_s) / g_build_prefix).lexically_normal()
            .string();
    std::vector<std::string> dep_cflags, dep_libs;
    for (const auto& kv : ext_deps) { // map: sorted by dep name
        if (!kv.second.cflags.empty()) dep_cflags.push_back(kv.second.cflags);
        if (!kv.second.libs.empty()) dep_libs.push_back(kv.second.libs);
    }
    // The resolved config feeds the plugin payload's context.env —
    // the SAME law as the sdk lane: a config entry whose env var is
    // declared rides the payload (env > .vcpmrc > default). The 3-arg
    // resolve NEVER prompts, NEVER blocks: CI-safe by construction. A
    // malformed rc degrades honestly (no overlay — the payload just carries
    // the process env). cfg_by_env is built ONCE, shared by every target.
    std::map<std::string, std::string> cfg_by_env;
    {
        const auto cfg = vcpm::config::resolve(
                m.config, (fs::path(project_root) / ".vcpmrc").string(),
                env_get);
        std::map<std::string, std::string> by_key;
        for (const auto& v : cfg.values) by_key[v.key] = v.value;
        for (const auto& [key, entry] : m.config) {
            auto it = by_key.find(key);
            if (it != by_key.end() && !it->second.empty())
                cfg_by_env[entry.env] = it->second;
        }
    }
    for (const auto& tgt : m.targets) {
        if (vcpm::manifest::detail::is_target_type(tgt.type)) continue;
        const auto exe_it = exe_by_name.find(tgt.type);
        if (exe_it == exe_by_name.end()) continue; // resolution died above
        vcpm::plugins::payload_opts opts;
        opts.project_root = project_root;
        opts.build_dir = build_dir;
        opts.target_name = tgt.name;
        opts.config = &tgt.config;
        opts.optimize_level = m.optimize; // -1 → JSON null
        opts.dep_cflags = dep_cflags;
        opts.dep_libs = dep_libs;
        opts.config_env = cfg_by_env; // Resolved config → context.env
        const auto payload = vcpm::plugins::build_payload(opts);
        const auto inv = vcpm::plugins::invoke_plugin(
            exe_it->second, payload.dump(), project_root);
        if (!inv.spawned) {
            result.errors.push_back("target \"" + tgt.name +
                                    "\": plugin \"" + tgt.type +
                                    "\" could not be invoked: " + inv.error);
            continue;
        }
        if (inv.exit_code != 0) {
            std::string msg = "target \"" + tgt.name + "\": plugin \"" +
                              tgt.type + "\" exited with code " +
                              std::to_string(inv.exit_code);
            if (!inv.err.empty()) msg += "\nplugin stderr:\n" + inv.err;
            result.errors.push_back(msg);
            continue;
        }
        nlohmann::json resp;
        try {
            resp = nlohmann::json::parse(inv.out);
        } catch (const std::exception& e) {
            result.errors.push_back("target \"" + tgt.name +
                                    "\": plugin \"" + tgt.type +
                                    "\" produced malformed JSON: " +
                                    e.what());
            continue;
        }
        vcpm::plugins::plugin_plan plan;
        std::vector<std::string> resp_errors;
        if (vcpm::plugins::validate_response(tgt.type, tgt.name, resp, plan,
                                             resp_errors)) {
            result.plans.push_back(std::move(plan));
        } else {
            for (const auto& e : resp_errors) result.errors.push_back(e);
        }
    }
    return result;
}

// The plugin-error exit channel: every diagnostic carries the manifest path.
void report_plugin_errors(const std::string& manifest_path,
                                 const std::vector<std::string>& errors) {
    for (const auto& e : errors)
        std::fprintf(stderr, "%s: error: %s\n", manifest_path.c_str(),
                     e.c_str());
}

// --- Registry deps — the forwarding law --------------------------------
//
// A root-level dep value {"registry": name, "package": pkg} forwards to a
// DECLARED registry. Two kinds, two laws:
//   - vcpm-git: the registry IS a directory tree of package sub-repos. The
//     wire url composes base + "/" + package (ALL trailing slashes stripped,
//     exactly one separator joined); the dep is rewritten IN PLACE to git-
//     kind, so the clone/pin-hierarchy/lock-evidence/lowering applies
//     unchanged. The lock key stays the MANIFEST key; the evidence url is
//     the composed url.
//   - vcpkg: the dep forwards as a bare name — and the KEY is already the
//     package name (the parse-time rename law). Lowering to the vcpkg
//     channel here makes it ride the wire like any string-form dep.
// Nested (transitive) registry deps still die in the merger — root-level
// scope only, mirroring the git scope. The parse law already killed
// undeclared registries and pin contradictions; this is the resolution
// law, not the validation law.

bool resolve_registry_deps(vcpm::manifest::model& root,
                          const std::string& origin) {
    std::vector<std::string> errors;
    for (auto& kv : root.deps) {
        vcpm::manifest::dep_spec& spec = kv.second;
        if (spec.source_kind != "registry") continue;
        const auto reg_it = root.registries.find(spec.source_registry);
        if (reg_it == root.registries.end()) {
            // The parse law already died on this; the safety net stays.
            errors.push_back(origin + ": error: dep \"" + kv.first +
                             "\": registry \"" + spec.source_registry +
                             "\" is not declared");
            continue;
        }
        const auto& rd = reg_it->second;
        if (rd.kind == "vcpm-git") {
            // The composed-url law: strip ALL trailing slashes, join with
            // exactly one separator. IN PLACE: resolve_git_deps (wired after
            // this call) clones, pins, locks, lowers — unchanged.
            spec.source_kind = "git";
            spec.source_git =
                rstrip_trailing_slashes(rd.url) + "/" + spec.source_package;
        } else {
            // vcpkg kind: lower to the vcpkg channel. The key IS the
            // package name (parse-time rename law); the registry form
            // carries no version spec, so the wire dep is bare.
            spec.source_kind.clear();
            spec.source_registry.clear();
            spec.source_package.clear();
        }
    }
    if (!errors.empty()) {
        for (const auto& e : errors) std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    return true;
}

// --- Git deps — the git channel's node_modules -------------------------
//
// A root-level dep value {"git": url, "tag"|"rev": pin} names a Git package.
// resolve_git_deps clones/fetches each into <root>/.dependencies/vcpm/<name>/,
// checks out the demanded commit, and records the evidence (full sha, verbatim
// from `git rev-parse HEAD` — never from hope). The pin hierarchy, npm's own
// law:
//   a. a manifest "rev" pin WINS over the lock — explicit commit intent;
//   b. otherwise the lock's commit WINS — tags move, the lock does not;
//   c. otherwise local truth: the tag resolves in the cache, or HEAD when
//      unpinned — no fetch without a pin asking for more.
// A lock url that contradicts the manifest dies naming both. After resolution
// each entry is rewritten IN PLACE to path-kind, so merge_path_deps consumes
// it transparently — one lowering law, zero merger changes.
//
// Registry kinds stay refused here (the registry channel answers them); nested git deps
// inside dep manifests die in the merger (root-level git only).
// Local file:// fixtures need no network — git is the transport.
bool resolve_git_deps(vcpm::manifest::model& root, const std::string& origin,
                      const fs::path& root_dir,
                      const vcpm::lockfile::model& lock,
                      std::map<std::string, vcpm::lockfile::git_pin>& pins_out) {
    std::vector<std::string> errors;

    for (auto& kv : root.deps) {
        const std::string& name = kv.first;
        vcpm::manifest::dep_spec& spec = kv.second;
        if (spec.source_kind != "git") continue;

        vcpm::lockfile::git_pin evidence;
        fs::path consumed;
        if (!clone_git_package(root_dir, name, spec.source_git,
                               spec.source_pin, spec.source_pin_is_tag,
                               lock, origin, evidence, consumed, errors))
            continue;

        // The evidence rides the lock (offline: it stays untouched — the
        // vendored bytes are the truth, never a fabricated pin).
        if (!evidence.rev.empty()) pins_out[name] = std::move(evidence);

        // ONE LOWERING LAW: the entry becomes path-kind, IN PLACE — the
        // merger consumes it without ever knowing git happened. Online:
        // the cache's root-relative path; offline: the vendor dir in place.
        spec.source_kind = "path";
        spec.source_path = g_offline ? consumed.string()
                                     : ".dependencies/vcpm/" + name;
        spec.source_git.clear();
        spec.source_pin.clear();
        spec.source_pin_is_tag = false;
    }

    if (!errors.empty()) {
        for (const auto& e : errors) std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    return true;
}

// Merge every path-kind dep of the root model, transitively. Returns false
// (with fully-formed diagnostics printed) when a dep manifest is missing,
// schema-broken, the graph cycles, or a target name collides. On success the
// root model IS the merged graph: dep lib targets ride alongside the root's
// own, app/test targets carry the ambient lib names in their deps, and m.deps
// holds only vcpkg-channel entries.
bool merge_path_deps(vcpm::manifest::model& root,
                     const std::string& root_manifest,
                     std::map<std::string, vcpm::ninja::external_dep_flags>*
                         ext_out,
                     const vcpm::lockfile::model* lock,
                     std::map<std::string, vcpm::lockfile::git_pin>*
                         git_pins,
                     const platform_id& plat,
                     std::map<std::string, std::vector<std::string>>*
                         graph_out) {
    path_dep_merger merger;
    merger.root = &root;
    merger.root_manifest_s = root_manifest;
    merger.ext_out = ext_out;
    // The platform identity the DEP manifests' when-blocks fold
    // under — the ROOT's own axis (one identity, every manifest; an empty
    // identity matches nothing: honest non-match, never a fabricated one).
    merger.plat = &plat;
    // The transitive graph's context — the lock (the pin
    // hierarchy's middle law), the pins ledger (the evidence channel), and
    // the DIAMOND LEDGER seeded from the root's OWN git resolutions: the
    // root's declaration is the explicit override for the entire graph
    // (the Cargo/npm law).
    merger.lock = lock;
    merger.pins_out = git_pins;
    if (git_pins)
        for (const auto& kv : *git_pins)
            merger.ledger.seed_root(kv.first, kv.second.url, kv.second.rev,
                                    {root.name, kv.first});
    std::error_code ec;
    const fs::path root_manifest_abs = fs::canonical(root_manifest, ec);
    merger.root_dir = ec
                          ? fs::path(root_manifest).parent_path().string()
                          : root_manifest_abs.parent_path().string();
    if (merger.root_dir.empty()) merger.root_dir = ".";
    // Seed the claim ledger + cycle stack with the root's own manifest: a
    // path dep naming the root itself is a cycle, and the root's targets own
    // their names in the one namespace. The frame carries the root's package
    // name — the provenance chains' vocabulary.
    for (const auto& t : root.targets) merger.claimed_by[t.name] = root.name;
    if (!ec) merger.stack.push_back({root_manifest_abs.string(), root.name});

    // git/registry kinds die honestly HERE, at the root's own declaration —
    // before any filesystem truth is consulted (the git and registry channels answer them).
    std::vector<std::pair<std::string, vcpm::manifest::dep_spec>> path_entries;
    for (const auto& kv : root.deps) {
        if (kv.second.source_kind.empty()) continue; // vcpkg channel: guard
        // The sdk channel consumes its OWN kind — merge_path_deps
        // is not their jurisdiction (resolve_sdk_deps owns them, and runs
        // AFTER the when-block fold). The prebuilt kind rides the
        // SAME carve-out — the vendor lane (resolve_sdk_deps's dispatch)
        // owns both channels; the install lane erases prebufts even
        // EARLIER (resolve_prebuilt_deps, before this function).
        if (kv.second.source_kind == "sdk" ||
            kv.second.source_kind == "prebuilt")
            continue;
        if (kv.second.source_kind != "path") {
            merger.errors.push_back(
                root_manifest + ": error: dep \"" + kv.first +
                "\": source kind \"" + kv.second.source_kind +
                "\" is not yet resolvable");
            continue;
        }
        path_entries.push_back(kv);
    }
    for (const auto& kv : path_entries) {
        std::error_code dec;
        const fs::path dep_dir =
            fs::path(merger.root_dir) / kv.second.source_path;
        const fs::path canon = fs::canonical(dep_dir, dec);
        if (dec) {
            merger.errors.push_back(root_manifest + ": error: path dep \"" +
                                    kv.first + "\" has no vcpm.json at \"" +
                                    kv.second.source_path + "\"");
            continue;
        }
        // THE CMAKE BRIDGE — no vcpm.json + CMakeLists.txt = a
        // legacy black-box: bridge it (out-of-tree cmake into
        // .dependencies/ext-cmake/<pkg>/), never parse its scripts. A dep
        // with NEITHER manifest falls through to merge_one's old honest
        // death — the bridge did not soften it. Git-kind deps arrive here
        // as path-kind (resolve_git_deps lowered them), so the git channel
        // rides this ONE law (the spec's "Git or path", one code path).
        std::error_code vce;
        if (!fs::is_regular_file(canon / "vcpm.json", vce) &&
            fs::is_regular_file(canon / "CMakeLists.txt", vce)) {
            merger.bridge_one(canon.string(), kv.first);
            continue;
        }
        merger.merge_one(canon.string(), kv.first);
    }

    // Law 5: path-kind entries are CONSUMED — the vcpkg channel never sees
    // them. (git/registry entries already died above; the map keeps only
    // vcpkg-channel truth.)
    for (auto it = root.deps.begin(); it != root.deps.end();)
        if (it->second.source_kind == "path")
            it = root.deps.erase(it);
        else
            ++it;

    // TOPOLOGICAL AMBIENT ORDER — the link line's law: the linker
    // scans archives left-to-right; a member pulled from an archive can
    // only be resolved by archives AFTER it. Merge order is NOT
    // topological — the verified pain: a one-sided cross-reference (only
    // lib-b references core; lib-a doesn't) died "undefined reference to
    // core_add" because libcore.a was scanned before libb_lib.a was ever
    // pulled. Every package's archives now come BEFORE the archives they
    // reference (dependents first), deterministic: Kahn over the
    // package-dep graph, merge-order tiebreak (no cross-edges: order
    // unchanged — the law untouched).
    {
        // Group the ambient targets by their lowering package (merge order
        // within a package). Every ambient target carries its package (law
        // 1 is the ONLY ambient push site) — the defensive skip never
        // fires and nothing can drop out.
        std::map<std::string, std::vector<std::string>> pkg_targets;
        std::map<std::string, int> merge_idx;
        int mi = 0;
        for (const auto& t : merger.ambient_libs) {
            const auto it = merger.target_pkg.find(t);
            if (it == merger.target_pkg.end()) continue; // defensive
            if (!merge_idx.count(it->second)) merge_idx[it->second] = mi++;
            pkg_targets[it->second].push_back(t);
        }
        // Edges: P -> Q ("P's targets precede Q's") for every dep P declares
        // that LOWERS. The dep key translates through the alias map (a key
        // and the dep manifest's own name may differ); a key that lowers to
        // nothing (vcpkg channel, died dep) carries no edge.
        std::map<std::string, std::vector<std::string>> edges;
        std::map<std::string, int> in_degree;
        for (const auto& kv : pkg_targets) in_degree[kv.first] = 0;
        for (const auto& kv : merger.pkg_deps) {
            if (!pkg_targets.count(kv.first)) continue;
            for (const auto& dk : kv.second) {
                const auto at = merger.alias_.find(dk);
                const std::string q =
                    at != merger.alias_.end() ? at->second : dk;
                if (q == kv.first || !pkg_targets.count(q)) continue;
                edges[kv.first].push_back(q);
                in_degree[q]++;
            }
        }
        // Kahn: process by merge order (the deterministic tiebreak).
        std::set<std::string> done;
        std::vector<std::string> ordered;
        while (done.size() < pkg_targets.size()) {
            std::string best;
            int best_idx = -1;
            for (const auto& kv : pkg_targets) {
                if (done.count(kv.first) || in_degree[kv.first] > 0) continue;
                const int idx =
                    merge_idx.count(kv.first) ? merge_idx[kv.first] : -1;
                if (best.empty() || (best_idx >= 0 && idx < best_idx)) {
                    best = kv.first;
                    best_idx = idx;
                }
            }
            if (best.empty()) {
                // Defensive backstop: a package cycle — the manifest cycle
                // check dies earlier; this is the honest gap's guard. The
                // remainder appends in merge order.
                for (const auto& kv : pkg_targets) {
                    if (done.count(kv.first)) continue;
                    done.insert(kv.first);
                    ordered.insert(ordered.end(), kv.second.begin(),
                                   kv.second.end());
                }
                break;
            }
            done.insert(best);
            ordered.insert(ordered.end(), pkg_targets[best].begin(),
                           pkg_targets[best].end());
            for (const auto& q : edges[best]) --in_degree[q];
        }
        merger.ambient_libs = ordered;
    }

    // THE GRAPH EXPORT — the transitive edges, keyed by cache name
    // (the lock's own namespace): package -> its dep keys (the raw demands
    // — cache names). The install's lock write attaches them to the git
    // pins (v2's "deps" member — the conditional law: no edges, v1's shape).
    if (graph_out) {
        for (const auto& kv : merger.pkg_deps) {
            const auto nk = merger.name_to_key_.find(kv.first);
            const std::string k =
                nk != merger.name_to_key_.end() ? nk->second : kv.first;
            (*graph_out)[k] = kv.second;
        }
    }

    // Ambient injection — the TWO halves of the ambient law:
    //   - app/test targets ride the path-dep LIBS (the emitter's
    //     declared-deps resolution does the rest: public includes on every
    //     compiled edge; archives / -l + rpath on every link edge; the
    //     link-order law extends, unbroken: objects, internal deps,
    //     path-dep libs, then the outside world).
    //   - lib targets ride the path-dep libs' PUBLIC INCLUDE DIRS through
    //     include_dirs — pure -I paths. A lib CANNOT take the deps injection:
    //     a lib->lib ambient dep would cycle the lib graph (it must be a
    //     DAG, the emitter's generation-time law), and the cross-target law
    //     forbids the root's own libs from declaring the lowered targets. So
    //     the includes half reaches them through include_dirs; the link half
    //     stays with app/test. Without this, a root lib's edge saw NONE of
    //     the dep's public headers and died on the first include (the
    //     aseprite fixmath-lib / base/base.h shape).
    if (!merger.ambient_libs.empty()) {
        // The ambient libs' public include dirs — root coordinates (already
        // rewritten at lowering), deduped, in ambient (topological) order.
        std::vector<std::string> ambient_includes;
        for (const auto& lib : merger.ambient_libs) {
            for (const auto& t : merger.root->targets) {
                if (t.name != lib) continue;
                for (const auto& inc : t.public_include_dirs)
                    if (std::find(ambient_includes.begin(),
                                  ambient_includes.end(),
                                  inc) == ambient_includes.end())
                        ambient_includes.push_back(inc);
                break;
            }
        }
        for (auto& t : merger.root->targets) {
            if (t.type == "app" || t.type == "test") {
                for (const auto& lib : merger.ambient_libs)
                    if (std::find(t.deps.begin(), t.deps.end(), lib) ==
                        t.deps.end())
                        t.deps.push_back(lib);
            } else if (t.type == "lib") {
                // push_back: the ambient dirs ride AFTER the target's own
                // include_dirs, so the target's own headers always win a
                // name collision (the -I order is semantic).
                for (const auto& inc : ambient_includes)
                    if (std::find(t.include_dirs.begin(),
                                  t.include_dirs.end(),
                                  inc) == t.include_dirs.end())
                        t.include_dirs.push_back(inc);
            }
        }
    }

    if (!merger.errors.empty()) {
        for (const auto& e : merger.errors)
            std::fprintf(stderr, "%s\n", e.c_str());
        return false;
    }
    return true;
}

// THE PREBUILT CHANNEL — prebuilt-kind deps are fetched + SHA-256-
// verified HERE, then ERASED from the install map: a prebuilt archive is
// not a vcpkg port (the consumption law's twin — the generated wire
// never leaks one as a port name, and merge_path_deps' honest refusal never
// sees the kind). THE TAMPER LAW: a digest mismatch deletes the tainted
// archive and dies naming expected AND actual — before any lock is born
// (the lane runs before every lock-write site). THE DIGEST LAW runs FIRST
// (a missing map entry dies before a single byte is fetched); the insecure
// opt-out skips digest AND verify. The downloader is PROBED (curl — the
// probe law); the cache is .dependencies/cache/prebuilt/.
bool resolve_prebuilt_deps(
    std::map<std::string, vcpm::manifest::dep_spec>& deps,
    const fs::path& deps_dir, bool& had_prebuilt,
    const vcpm::lockfile::model* lock,
    std::map<std::string, vcpm::lockfile::prebuilt_pin>* pins_out) {
    const platform_id plat = current_platform_identity();
    for (auto it = deps.begin(); it != deps.end();) {
        if (it->second.source_kind != "prebuilt") {
            ++it;
            continue;
        }
        had_prebuilt = true;
        const std::string name = it->first;
        const vcpm::manifest::dep_spec& spec = it->second;
        // THE BYPASS LAW — envOverride names the env var; a SET
        // non-empty value IS the root: no download, no verification, no
        // extraction (a developer's local build substitutes cleanly).
        // Unset falls through to the download channel.
        if (!spec.prebuilt_env_override.empty()) {
            const char* val =
                std::getenv(spec.prebuilt_env_override.c_str());
            if (val && *val != '\0') {
                it = deps.erase(it);
                continue;
            }
        }
        const std::string url = vcpm::prebuilt::substitute_url(
            spec.prebuilt_url, plat.os, plat.arch, plat.triple,
            spec.prebuilt_version);
        const std::string dest =
            (deps_dir / "cache" / "prebuilt" /
             vcpm::prebuilt::cache_file_name(name, spec.prebuilt_version,
                                             url))
                .string();
        std::string digest;
        if (!spec.prebuilt_insecure) {
            const auto dg = vcpm::prebuilt::resolve_digest(
                spec.prebuilt_sha256, spec.prebuilt_sha256_map, plat.os,
                plat.arch, plat.triple);
            if (!dg.ok) {
                std::fprintf(stderr, "vcpm: error: prebuilt dep \"%s\": %s\n",
                             name.c_str(), dg.error.c_str());
                return false;
            }
            digest = dg.digest;
        }
        // THE CONTRADICTION LAW — the lock's recorded pin is the
        // evidence of the LAST verified resolution; a manifest digest
        // contradicting it dies FAST, naming both, BEFORE any fetch (the
        // declaration's honesty, not the bytes' — the tamper law stays the
        // bytes' law). Case-insensitive hex: the verify law's vocabulary.
        if (!digest.empty() && lock) {
            const auto pit = lock->prebuilt.find(name);
            if (pit != lock->prebuilt.end()) {
                auto lower = [](const std::string& s) {
                    std::string o;
                    for (char c : s)
                        o += static_cast<char>(
                            std::tolower(static_cast<unsigned char>(c)));
                    return o;
                };
                if (lower(digest) != lower(pit->second.sha256)) {
                    std::fprintf(stderr,
                                 "vcpm: error: prebuilt dep \"%s\": "
                                 "vcpm.lock pin sha256 contradicts the "
                                 "manifest (lock: %s, manifest: %s)\n",
                                 name.c_str(),
                                 pit->second.sha256.c_str(),
                                 digest.c_str());
                    return false;
                }
            }
        }
        // THE CACHE-HIT LAW — the cached archive IS the evidence:
        // zero downloads on a hit. Verification STILL runs (the tamper law
        // covers "the downloaded OR CACHED archive"). THE OFFLINE LAW:
        // --offline forbids downloads outright; nothing cached dies fast
        // naming the archive AND the cache path (the git lane's honest-death
        // precedent).
        std::error_code cec;
        const bool cached = fs::exists(dest, cec);
        if (g_offline && !cached) {
            std::fprintf(stderr,
                         "vcpm: error: prebuilt dep \"%s\": --offline "
                         "forbids downloads; cached archive missing: %s\n",
                         name.c_str(), dest.c_str());
            return false;
        }
        if (!cached) {
            const auto fr = vcpm::prebuilt::fetch(url, dest);
            if (!fr.ok) {
                std::fprintf(stderr,
                             "vcpm: error: prebuilt dep \"%s\": %s\n",
                             name.c_str(), fr.error.c_str());
                return false;
            }
        }
        if (!digest.empty()) {
            const auto vr = vcpm::prebuilt::verify_file(dest, digest);
            if (!vr.ok) {
                std::error_code rec;
                fs::remove(dest, rec); // THE TAMPER LAW: the archive dies
                std::fprintf(stderr,
                             "vcpm: error: prebuilt dep \"%s\": %s "
                             "(tainted archive deleted: %s)\n",
                             name.c_str(), vr.error.c_str(), dest.c_str());
                return false;
            }
        }
        // THE EXTRACTION — the verified archive unpacks into
        // .dependencies/prebuilt/<name>-<version>-<triple>/ (the
        // layout; the flag lane consumes this root). THE ZIP-SLIP LAW:
        // tainted entries (leading "/" or a ".." component) die NAMING the
        // entry, BEFORE a single byte is written; the fresh-root law keeps
        // the tree deterministic. THE ROOT LAW's single source of truth:
        // prebuilt_root_dir — the build lane must agree on the path.
        const std::string extract_root =
            vcpm::prebuilt::prebuilt_root_dir(deps_dir.string(), name,
                                              spec.prebuilt_version,
                                              plat.triple);
        const auto er = vcpm::prebuilt::extract(dest, extract_root);
        if (!er.ok) {
            std::fprintf(stderr, "vcpm: error: prebuilt dep \"%s\": %s\n",
                         name.c_str(), er.error.c_str());
            return false;
        }
        // THE PIN EMISSION — the verified evidence rides the lock:
        // the version + the RESOLVED (substituted) url + the verified
        // digest (the drawn lockfile shape: {version, url, sha256}). An
        // insecure dep records NOTHING — no verification demanded, no
        // evidence recorded (the lockfile's evidence law).
        if (!digest.empty() && pins_out)
            (*pins_out)[name] = vcpm::lockfile::prebuilt_pin{
                spec.prebuilt_version, url, digest};
        it = deps.erase(it);
    }
    return true;
}

} // namespace vcpm::cli
