// src/vcpm/lockfile.hpp — vcpm's lockfile: the generated resolution history.
//
// npm's package-lock lineage, C++ edition. `vcpm install` writes vcpm.lock at
// the project root recording what the dependency graph ACTUALLY resolved to,
// so later installs are reproducible across machines and time. The laws:
//
//   - The pinned shape is closed and camelCase (CAMELCASE LAW):
//       {"lockfileVersion": 1, "dependencies": {"<name>": <pin>}}
//     where <pin> is EITHER a string (vcpkg channel: the resolved version,
//     verbatim) OR an object {"url": ..., "rev": ...} (git channel: the
//     resolved commit, evidence from git rev-parse). Unknown top-level fields
//     die at parse time, not in some future vcpm.
//   - TOP-LEVEL ONLY: the lock records the project's declared deps, not
//     vcpkg's tooling (vcpkg-cmake rides the status file, never the lock).
//     Transitive history is vcpkg's domain (its baselines); schema sprawl is
//     the product killer.
//   - Versions come VERBATIM from vcpkg's own status file (dpkg-control
//     stanzas — probed 2026-12-11 on diesel). Evidence, not folklore.
//   - Determinism: sorted keys, stable indent, no paths, no timestamps. The
//     same resolution produces byte-identical lockfiles, everywhere, forever.
//   - Totality: the parse never throws; every input yields a consistent
//     result with positional diagnostics (the sacred total-parser law,
//     inherited from the JSON frontend and the manifest schema).
#pragma once

#include "json.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace vcpm::lockfile {

// A git-channel pin: the commit a git dep resolved to, born from evidence
// (git rev-parse), never from hope. Closed shape: url and rev are required
// and non-empty; the parse enforces it positionally.
struct git_pin {
    std::string url;
    std::string rev;
    // V21-R4: the transitive deps edges (lockfileVersion 2's addition —
    // the package's own demands, cache names). EMPTY = v1's exact shape:
    // the writer's conditional law (no edges, no member, byte-identical v1).
    std::vector<std::string> deps;
};

// V25-R5: a prebuilt-channel pin: the evidence of a VERIFIED prebuilt
// resolution — the version, the RESOLVED (substituted) url, and the
// verified digest. Closed shape: all three required and non-empty; the
// parse enforces it positionally. Evidence, not hope (the lockfile law):
// an insecure dep records NOTHING (no verification demanded, no evidence
// recorded).
struct prebuilt_pin {
    std::string version;
    std::string url;
    std::string sha256;
};

// The resolved history: three channels, one dependency namespace. The vcpkg
// channel maps name -> version (verbatim from vcpkg's status file); the git
// channel maps name -> {url, rev}; the prebuilt channel (V25-R5) maps name
// -> {version, url, sha256}. std::map keeps all three sorted, which is
// half of the determinism law (the other half is the write format).
struct model {
    std::map<std::string, std::string> deps;
    std::map<std::string, git_pin> git;
    std::map<std::string, prebuilt_pin> prebuilt;
};

struct parse_result {
    bool ok = false;
    model value;                      // valid iff ok
    std::vector<json::error> errors;  // empty iff ok
};

namespace detail {

// Trims leading/trailing ASCII whitespace; dpkg-control lines are scanned
// one field per line, so continuation semantics never arise.
inline std::string_view trim(std::string_view s) {
    const auto not_ws = [](char c) {
        return c != ' ' && c != '\t' && c != '\r' && c != '\n';
    };
    size_t b = 0, e = s.size();
    while (b < e && !not_ws(s[b])) ++b;
    while (e > b && !not_ws(s[e - 1])) --e;
    return s.substr(b, e - b);
}

} // namespace detail

// Total parse of a vcpm.lock document. Never throws; every input yields a
// consistent result (ok <=> no errors). The closed-shape checks mirror the
// manifest's: unknown top-level fields die HERE, at parse time.
inline parse_result parse(std::string_view text) {
    parse_result pr;
    const std::string src(text);
    auto jr = json::parse(text, "vcpm.lock");
    if (!jr.ok) {
        pr.errors = std::move(jr.errors);
        return pr;
    }

    const auto& v = jr.value;
    auto diagnose = [&](const nlohmann::json& at, const std::string& msg) {
        json::error e;
        size_t line = 1, col = 1;
        json::detail::locate(src, at.start_pos(), line, col);
        e.line = line;
        e.col = col;
        e.message = msg;
        pr.errors.push_back(std::move(e));
    };

    if (!v.is_object()) {
        diagnose(v, "lockfile must be a JSON object");
        return pr;
    }

    // V21-R4: the version pre-scan — the git-pin shape check below gates
    // "deps" on the version (nlohmann's object iteration is alphabetical:
    // "dependencies" walks BEFORE "lockfileVersion" — the walk needs the
    // version in hand, not hope). 0 = absent or non-integer: the walk's own
    // diagnoses own that.
    long long lock_version = 0;
    const auto vit = v.find("lockfileVersion");
    if (vit != v.end() && vit->is_number_integer())
        lock_version = vit->get<long long>();

    // Closed top-level schema: lockfileVersion + dependencies (both
    // required) + prebuilt (V25-R5: optional — born only when a verified
    // prebuilt resolution exists).
    bool have_version = false;
    bool have_deps = false;
    for (auto it = v.begin(); it != v.end(); ++it) {
        const std::string_view key = it.key();
        if (key == "lockfileVersion") {
            have_version = true;
            if (!it.value().is_number_integer()) {
                diagnose(it.value(),
                         "lockfileVersion must be an integer "
                         "(this vcpm writes versions 1 and 2)");
            } else if (it.value().get<long long>() != 1 &&
                       it.value().get<long long>() != 2) {
                diagnose(it.value(),
                         "unsupported lockfileVersion " +
                             std::to_string(it.value().get<long long>()) +
                             " (this vcpm reads versions 1 and 2)");
            }
        } else if (key == "dependencies") {
            have_deps = true;
            if (!it.value().is_object()) {
                diagnose(it.value(), "dependencies must be a JSON object");
            } else {
                for (auto dit = it.value().begin(); dit != it.value().end();
                     ++dit) {
                    const std::string name = dit.key();
                    if (dit.value().is_string()) {
                        // vcpkg channel: the resolved version, verbatim. The
                        // string shape needs no further validation — it came
                        // from vcpkg's own status file, evidence.
                        continue;
                    }
                    if (!dit.value().is_object()) {
                        diagnose(
                            dit.value(),
                            "dependency pin for \"" + name +
                                "\" must be a string (the vcpkg channel) or "
                                "an object {url, rev} (the git channel)");
                        continue;
                    }
                    // Git channel: the closed shape {url, rev} — both required,
                    // both non-empty strings. Unknown members die HERE, at parse
                    // time, not in some future vcpm (the closed-shape law).
                    bool have_url = false, have_rev = false;
                    for (auto mit = dit.value().begin();
                         mit != dit.value().end(); ++mit) {
                        const std::string_view mkey = mit.key();
                        if (mkey == "url") {
                            have_url = true;
                            if (!mit.value().is_string() ||
                                mit.value().get<std::string>().empty()) {
                                diagnose(
                                    mit.value(),
                                    "git pin \"url\" for \"" + name +
                                        "\" must be a non-empty string");
                            }
                        } else if (mkey == "rev") {
                            have_rev = true;
                            if (!mit.value().is_string() ||
                                mit.value().get<std::string>().empty()) {
                                diagnose(
                                    mit.value(),
                                    "git pin \"rev\" for \"" + name +
                                        "\" must be a non-empty string");
                            }
                        } else if (mkey == "deps") {
                            // V21-R4: the v2 shape — the transitive edges.
                            // v1 pins carry exactly url and rev: "deps" on
                            // a v1 lock dies HERE, naming the version (the
                            // closed-shape law, version-gated).
                            if (lock_version != 2) {
                                diagnose(
                                    mit.value(),
                                    "field \"deps\" requires "
                                    "lockfileVersion 2 (v1 git pins carry "
                                    "exactly url and rev)");
                            } else if (!mit.value().is_array()) {
                                diagnose(
                                    mit.value(),
                                    "git pin \"deps\" for \"" + name +
                                        "\" must be an array of package names");
                            } else {
                                for (const auto& el : mit.value()) {
                                    if (!el.is_string() ||
                                        el.get<std::string>().empty()) {
                                        diagnose(
                                            el,
                                            "git pin \"deps\" entries for \"" +
                                                name +
                                                "\" must be non-empty strings");
                                    }
                                }
                            }
                        } else {
                            diagnose(
                                mit.value(),
                                "unknown git pin field \"" +
                                    std::string(mkey) + "\" for \"" + name +
                                    "\" (git pins carry exactly url, rev, and "
                                    "— on version 2 — deps)");
                        }
                    }
                    if (!have_url) {
                        diagnose(dit.value(),
                                 "git pin for \"" + name +
                                     "\" is missing field \"url\"");
                    }
                    if (!have_rev) {
                        diagnose(dit.value(),
                                 "git pin for \"" + name +
                                     "\" is missing field \"rev\"");
                    }
                }
            }
        } else if (key == "prebuilt") {
            // V25-R5: the prebuilt channel — the verified evidence of
            // prebuilt resolutions. Closed shape per pin: {version, url,
            // sha256}, all required and non-empty strings; unknown members
            // die HERE, at parse time, not in some future vcpm.
            if (!it.value().is_object()) {
                diagnose(it.value(), "prebuilt must be a JSON object");
            } else {
                for (auto pit = it.value().begin(); pit != it.value().end();
                     ++pit) {
                    const std::string name = pit.key();
                    if (!pit.value().is_object()) {
                        diagnose(pit.value(),
                                 "prebuilt pin for \"" + name +
                                     "\" must be an object "
                                     "{version, url, sha256}");
                        continue;
                    }
                    bool have_ver = false, have_url = false, have_sha = false;
                    for (auto mit = pit.value().begin();
                         mit != pit.value().end(); ++mit) {
                        const std::string_view mkey = mit.key();
                        if (mkey == "version" || mkey == "url" ||
                            mkey == "sha256") {
                            if (!mit.value().is_string() ||
                                mit.value().get<std::string>().empty()) {
                                diagnose(
                                    mit.value(),
                                    "prebuilt pin \"" + std::string(mkey) +
                                        "\" for \"" + name +
                                        "\" must be a non-empty string");
                            }
                            if (mkey == "version")
                                have_ver = true;
                            else if (mkey == "url")
                                have_url = true;
                            else
                                have_sha = true;
                        } else {
                            diagnose(
                                mit.value(),
                                "unknown prebuilt pin field \"" +
                                    std::string(mkey) + "\" for \"" + name +
                                    "\" (prebuilt pins carry exactly "
                                    "version, url, sha256)");
                        }
                    }
                    if (!have_ver)
                        diagnose(pit.value(),
                                 "prebuilt pin for \"" + name +
                                     "\" is missing field \"version\"");
                    if (!have_url)
                        diagnose(pit.value(),
                                 "prebuilt pin for \"" + name +
                                     "\" is missing field \"url\"");
                    if (!have_sha)
                        diagnose(pit.value(),
                                 "prebuilt pin for \"" + name +
                                     "\" is missing field \"sha256\"");
                }
            }
        } else {
            diagnose(it.value(),
                     "unknown field \"" + std::string(key) +
                         "\" (lockfile fields: lockfileVersion, "
                         "dependencies, prebuilt)");
        }
    }
    if (!have_version) {
        diagnose(v, "missing field \"lockfileVersion\"");
    }
    if (!have_deps) {
        diagnose(v, "missing field \"dependencies\"");
    }

    if (pr.errors.empty()) {
        for (auto it = v["dependencies"].begin();
             it != v["dependencies"].end(); ++it) {
            if (it.value().is_string()) {
                pr.value.deps[it.key()] = it.value().get<std::string>();
            } else {
                // The shape was validated above: url and rev are present and
                // non-empty strings; deps (v2) is a validated array. The
                // extraction cannot fail.
                git_pin pin;
                pin.url = it.value()["url"].get<std::string>();
                pin.rev = it.value()["rev"].get<std::string>();
                if (it.value().contains("deps"))
                    for (const auto& el : it.value()["deps"])
                        pin.deps.push_back(el.get<std::string>());
                pr.value.git[it.key()] = std::move(pin);
            }
        }
        const auto preb = v.find("prebuilt");
        if (preb != v.end()) {
            for (auto pit = preb->begin(); pit != preb->end(); ++pit) {
                // The shape was validated above: version, url and sha256
                // are present and non-empty strings. The extraction cannot
                // fail.
                prebuilt_pin pin;
                pin.version = pit.value()["version"].get<std::string>();
                pin.url = pit.value()["url"].get<std::string>();
                pin.sha256 = pit.value()["sha256"].get<std::string>();
                pr.value.prebuilt[pit.key()] = std::move(pin);
            }
        }
    }
    pr.ok = pr.errors.empty();
    return pr;
}

// Extracts resolved Package -> rendered Version pairs from a vcpkg status
// file (dpkg-control format: stanzas of "Field: value" lines, separated by
// blank lines). The status file splits Version from Port-Version; the
// resolved version renders as `version#port-version` when the port-version is
// nonzero (`vcpkg help versioning`, probed 2026-12-14: an exact pin must
// carry the rendered form or die in the registry's history fetch). TOTAL:
// malformed input yields whatever evidence it honestly holds — the file is
// vcpkg's, not ours, and a lockfile must never be born from a crash. Lines
// without a colon, unknown fields, and continuation lines are ignored.
inline std::map<std::string, std::string> extract_from_status(
    std::string_view text) {
    std::map<std::string, std::string> out;
    std::string package; // current stanza's Package, "" between stanzas
    std::string version; // current stanza's Version
    long long port_version = 0;
    auto flush = [&]() {
        if (!package.empty() && !version.empty()) {
            std::string rendered = version;
            if (port_version > 0)
                rendered += "#" + std::to_string(port_version);
            out[package] = std::move(rendered);
        }
        package.clear();
        version.clear();
        port_version = 0;
    };
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string_view line =
            text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const auto field = detail::trim(line);
        if (field.empty()) {
            flush(); // blank line = stanza boundary
        } else {
            const auto colon = field.find(':');
            if (colon != std::string_view::npos) {
                const std::string_view key = detail::trim(
                    field.substr(0, colon));
                const std::string_view val = detail::trim(
                    field.substr(colon + 1));
                if (key == "Package") {
                    // A second Package: line starts a new stanza even without
                    // a blank line between (totality over pedantry).
                    flush();
                    package = std::string(val);
                } else if (key == "Version" && !package.empty()) {
                    version = std::string(val);
                } else if (key == "Port-Version" && !package.empty()) {
                    // Total: only all-digit values count; anything else
                    // degrades to 0 (no suffix). No stoll, no throws.
                    long long pv = 0;
                    bool numeric = !val.empty();
                    for (const char c : val) {
                        if (c < '0' || c > '9') {
                            numeric = false;
                            break;
                        }
                        if (pv < 1000000000000000000LL)
                            pv = pv * 10 + (c - '0');
                    }
                    if (numeric) port_version = pv;
                }
            }
            // Unknown fields and colon-less lines: ignored, honestly.
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    flush(); // the final stanza, if the file lacks a trailing blank line
    return out;
}

// The deterministic write: sorted keys (std::map iteration order), stable
// 2-space indent, trailing newline. No paths, no timestamps — byte-identical
// lockfiles for identical resolutions, on every machine, forever. Both
// channels ride ONE dependencies map, sorted together: a name is either a
// string pin (vcpkg) or an object pin (git); the same name in both maps is a
// contradiction the model never produces, and std::map's key-merge makes the
// write deterministic even if it ever did.
inline bool write(const std::filesystem::path& path, const model& m) {
    nlohmann::json gen;
    // V21-R4: THE CONDITIONAL LAW — version 2 IFF any git pin carries
    // transitive edges; no edges, byte-identical v1 (V10's pins live).
    bool has_edges = false;
    for (const auto& kv : m.git)
        if (!kv.second.deps.empty()) has_edges = true;
    gen["lockfileVersion"] = has_edges ? 2 : 1;
    nlohmann::json deps = nlohmann::json::object();
    for (const auto& kv : m.deps) deps[kv.first] = kv.second;
    for (const auto& kv : m.git) {
        nlohmann::json pin = nlohmann::json::object();
        pin["url"] = kv.second.url;
        pin["rev"] = kv.second.rev;
        if (!kv.second.deps.empty()) {
            nlohmann::json edges = nlohmann::json::array();
            for (const auto& d : kv.second.deps) edges.push_back(d);
            pin["deps"] = std::move(edges);
        }
        deps[kv.first] = std::move(pin);
    }
    gen["dependencies"] = deps;
    // V25-R5: the prebuilt channel rides the SAME lock — only when pins
    // exist (an empty channel is never born: the no-prebuilt resolution's
    // bytes stay byte-identical).
    if (!m.prebuilt.empty()) {
        nlohmann::json preb = nlohmann::json::object();
        for (const auto& kv : m.prebuilt) {
            nlohmann::json pin = nlohmann::json::object();
            pin["version"] = kv.second.version;
            pin["url"] = kv.second.url;
            pin["sha256"] = kv.second.sha256;
            preb[kv.first] = std::move(pin);
        }
        gen["prebuilt"] = std::move(preb);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << gen.dump(2) << "\n";
    return static_cast<bool>(out);
}

} // namespace vcpm::lockfile