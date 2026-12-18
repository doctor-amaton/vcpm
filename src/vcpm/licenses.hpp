// src/vcpm/licenses.hpp — V23: LICENSE EVIDENCE, the SBOM's raw material.
//
// The drawn spec assumed the evidence came from share/<port>/vcpkg.json or a
// CONTROL stanza. PROBED FALSE on the real installed layout (diesel's
// .dependencies, 2026-12): share/<port>/ carries NEITHER. What it DOES carry
// is vcpkg's OWN per-port SPDX document — vcpkg.spdx.json, whose port package
// carries licenseConcluded (real SPDX identifiers, compound expressions
// included: "(FTL OR GPL-2.0-or-later)", "BSD-2-Clause AND ISC") — beside the
// raw `copyright` file. This extractor reads what vcpkg itself concluded
// (provenance over folklore) and hashes the copyright file, never parsing it.
//
// THE HONOR LAW: a license is only ever reported when a source states it.
// Absent sources degrade to "NOASSERTION" / an empty hash — an honest
// "nothing found", never a fabricated license. vcpm does not guess licenses.
#pragma once

#include "json.hpp"
#include "manifest.hpp"
#include "sha256.hpp"

#include <system_error>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace vcpm::licenses {

namespace fs = std::filesystem;

// One package's license evidence — the record the SBOM emitters and the
// copyleft gate consume. `license` is an SPDX expression (compound included)
// or "NOASSERTION"; `copyright_sha256` is "" when no copyright file is
// installed; `source` names where the LICENSE came from (provenance):
// "vcpkg.spdx.json" | "none".
struct evidence {
    std::string name;
    std::string license;
    std::string copyright_sha256;
    std::string source;
};

namespace detail {

// Reads a whole file into `out`. TOTAL: returns false (and leaves `out`
// untouched) when the file cannot be opened; never throws.
inline bool read_file(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// Scans a file for the FIRST "SPDX-License-Identifier: <id>" line (leading
// whitespace tolerated; \r-tolerant for CRLF). Returns the identifier (""
// when absent). This is the deterministic SPDX header detection — the SPDX
// spec's own machine-readable tag, never heuristic license-text guessing.
inline std::string spdx_header_scan(const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return "";
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return "";
    const std::string key = "SPDX-License-Identifier:";
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t pos = line.find_first_not_of(" \t");
        if (pos == std::string::npos) continue; // blank line
        const std::string trimmed = line.substr(pos);
        if (trimmed.rfind(key, 0) != 0) continue; // not the SPDX tag
        const std::string id = trimmed.substr(key.size());
        const std::size_t b = id.find_first_not_of(" \t\r");
        const std::size_t e = id.find_last_not_of(" \t\r");
        if (b == std::string::npos || e == std::string::npos || e < b)
            continue; // empty identifier — not evidence
        return id.substr(b, e - b + 1);
    }
    return "";
}

} // namespace detail

// V23-R2: the vcpkg-port channel. Reads the installed port at
// <dependencies_dir>/installed/<triplet>/share/<port_name>/ — the layout
// vcpm's own install normalizes into (vcpkg_installed/<triplet> ->
// installed/<triplet>).
//
// The license is vcpkg's OWN conclusion: the licenseConcluded of the port
// package in vcpkg.spdx.json — the package whose name is EXACTLY the port
// name (the binary "<name>:<triplet>" and the upstream repo-named packages
// are never the port; mistaking one surfaces the wrong license). The
// copyright file is hashed, never parsed. Absent or malformed sources degrade
// to NOASSERTION — honestly, and never throwing.
inline evidence from_installed_vcpkg_port(const fs::path& dependencies_dir,
                                          const std::string& triplet,
                                          const std::string& port_name) {
    evidence ev;
    ev.name = port_name;
    ev.license = "NOASSERTION";
    ev.source = "none";

    const fs::path share =
        dependencies_dir / "installed" / triplet / "share" / port_name;

    std::error_code ec; // the filesystem calls below are TOTAL (no throws)

    // Channel 1: vcpkg's own SPDX conclusion.
    const fs::path spdx = share / "vcpkg.spdx.json";
    std::string text;
    if (fs::is_regular_file(spdx, ec) && detail::read_file(spdx, text)) {
        const auto jr = json::parse(text, spdx.string());
        if (jr.ok && jr.value.is_object() && jr.value.contains("packages") &&
            jr.value["packages"].is_array()) {
            for (const auto& pkg : jr.value["packages"]) {
                if (!pkg.is_object() || !pkg.contains("name") ||
                    !pkg["name"].is_string())
                    continue;
                if (pkg["name"].get<std::string>() != port_name)
                    continue;
                // THE PORT PACKAGE — found; take its conclusion, stop.
                if (pkg.contains("licenseConcluded") &&
                    pkg["licenseConcluded"].is_string()) {
                    const std::string lic =
                        pkg["licenseConcluded"].get<std::string>();
                    if (!lic.empty()) {
                        ev.license = lic;
                        ev.source = "vcpkg.spdx.json";
                    }
                }
                break;
            }
        }
    }

    // Channel 2: the installed copyright file — hashed, never parsed.
    const fs::path copyright = share / "copyright";
    std::string bytes;
    if (fs::is_regular_file(copyright, ec) && detail::read_file(copyright, bytes)) {
        ev.copyright_sha256 = sha256::hex(bytes);
    }

    return ev;
}

// V23-R3: the native (path/git) channel. Reads a native vcpm package's
// license from its directory:
//   1. the package's own vcpm.json "license" field (the manifest's declared
//      license — the primary evidence);
//   2. deterministic SPDX header detection: the first "SPDX-License-
//      Identifier:" line in LICENSE, then COPYING;
//   3. "NOASSERTION" when nothing states a license.
// THE HONOR LAW applies: a license is only ever reported when a source states
// it; a manifest "license" that is not a string degrades to the fallback, and
// an empty source tree degrades to NOASSERTION — never a fabrication.
inline evidence from_native_package(const fs::path& package_dir,
                                     const std::string& name) {
    evidence ev;
    ev.name = name;
    ev.license = "NOASSERTION";
    ev.source = "none";

    std::error_code ec; // the filesystem calls below are TOTAL (no throws)

    // Channel 1: the package's own vcpm.json "license".
    const fs::path manifest = package_dir / "vcpm.json";
    if (fs::is_regular_file(manifest, ec)) {
        std::string text;
        if (detail::read_file(manifest, text)) {
            const auto jr = json::parse(text, manifest.string());
            if (jr.ok && jr.value.is_object() &&
                jr.value.contains("license") &&
                jr.value["license"].is_string()) {
                const std::string lic =
                    jr.value["license"].get<std::string>();
                if (!lic.empty()) {
                    ev.license = lic;
                    ev.source = "vcpm.json";
                }
            }
        }
    }

    // Channel 2: SPDX header detection on LICENSE, then COPYING.
    if (ev.license == "NOASSERTION") {
        for (const char* candidate : {"LICENSE", "COPYING"}) {
            const std::string id =
                detail::spdx_header_scan(package_dir / candidate);
            if (!id.empty()) {
                ev.license = id;
                ev.source = candidate;
                break;
            }
        }
    }

    return ev;
}

// V23-R4: the SDK channel — the drawn spec's LAST extractor source. A vendor
// SDK locator MAY declare an optional "license" (the closed schema grew that
// one known member). For an SDK there is no installed SPDX document to read;
// the locator's declaration IS the evidence. THE HONOR LAW applies: a license
// is only ever reported when the locator states it — absent degrades to
// honest NOASSERTION, never a fabrication.
inline evidence from_sdk_locator(const manifest::sdk_spec& spec,
                                 const std::string& name) {
    evidence ev;
    ev.name = name;
    ev.license = "NOASSERTION";
    ev.source = "none";
    if (!spec.license.empty()) {
        ev.license = spec.license;
        ev.source = "sdk locator";
    }
    return ev;
}

} // namespace vcpm::licenses