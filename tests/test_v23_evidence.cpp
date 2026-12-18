// tests/test_v23_evidence.cpp — V23-R2: THE LICENSE EVIDENCE EXTRACTOR
// (the vcpkg-port channel).
//
// WHY THIS RUNG EXISTS: the SBOM emitters and the copyleft gate both consume
// per-package license evidence. The drawn spec assumed that evidence came from
// share/<port>/vcpkg.json or a CONTROL stanza — PROBED FALSE on the real
// installed layout (diesel's .dependencies, 2026-12): share/<port>/ carries
// NEITHER. What it DOES carry is vcpkg's OWN per-port SPDX document
// (vcpkg.spdx.json — its port package carries licenseConcluded: real SPDX
// identifiers, compound expressions included) beside the raw `copyright`
// file. The extractor reads what vcpkg itself concluded — provenance over
// folklore — and hashes the copyright file, never parsing it.
//
// The laws pinned here, each a claim the implementation must honor:
//   1. THE HONOR-SOURCE LAW — the license is vcpkg's licenseConcluded from
//      the installed vcpkg.spdx.json, VERBATIM (compound expressions ride
//      verbatim). Never guessed, never fabricated.
//   2. THE HONOR-DEGRADE LAW — absent sources degrade honestly: no spdx.json
//      (or no matching package / no licenseConcluded) => "NOASSERTION"; no
//      copyright file => empty hash. An honest "nothing found", never a lie.
//   3. THE HASH LAW — copyright_sha256 is the SHA-256 (FIPS 180-4) of the
//      installed copyright file's exact bytes, pinned here by the NIST "abc"
//      vector — an INDEPENDENT oracle (the implementation is not its own
//      witness; the published standard's value is).
//   4. THE PORT-PACKAGE LAW — the port package is the one whose name is
//      EXACTLY the port name; the binary package ("<name>:<triplet>") and the
//      upstream package (its own repo name) are NOT the port and are never
//      mistaken for it (a wrong match would surface the wrong license).
//   5. THE TOTALITY LAW — a malformed vcpkg.spdx.json degrades to NOASSERTION;
//      the extractor never throws, never crashes on bad evidence.
//   6. THE BOOTSTRAP SYNC GATE — this suite rides `make check` (V16-R5).
//
// Magic numbers are evidence: every literal below is a claim.

#include "vcpm/licenses.hpp"
#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v23evidence-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

// The NIST FIPS 180-4 vector for "abc" — the published standard's own value,
// an INDEPENDENT oracle for the copyright hash (not vcpm's sha256's opinion
// of itself).
static const char* k_sha256_abc =
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

// The installed-port shape the extractor reads:
//   <root>/dependencies/installed/<triplet>/share/<port>/
// (vcpm's install normalizes vcpkg_installed/<triplet> into installed/<triplet>).
static std::string deps_dir(const std::string& root) {
    return root + "/dependencies";
}
static std::string share_dir(const std::string& root, const std::string& port) {
    return root + "/dependencies/installed/x64-linux/share/" + port;
}

// ---------------------------------------------------------------------------
// 1. the full port: vcpkg.spdx.json (licenseConcluded) + a copyright file.
// ---------------------------------------------------------------------------
static void test_full_port() {
    std::string root = make_tmpdir();
    write_file(share_dir(root, "test-port") + "/vcpkg.spdx.json",
               R"JSON({"spdxVersion":"SPDX-2.3","name":"test-port:x64-linux@1.0.0","packages":[{"name":"test-port","versionInfo":"1.0.0","licenseConcluded":"MIT"}]})JSON");
    write_file(share_dir(root, "test-port") + "/copyright", "abc");

    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "test-port");
    CHECK_EQ(ev.name, std::string("test-port"));
    CHECK_EQ(ev.license, std::string("MIT"));
    CHECK_EQ(ev.copyright_sha256, std::string(k_sha256_abc));
    CHECK_EQ(ev.source, std::string("vcpkg.spdx.json"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 2. a port with a license but NO copyright file: the hash degrades to "".
// ---------------------------------------------------------------------------
static void test_spdx_no_copyright() {
    std::string root = make_tmpdir();
    write_file(share_dir(root, "test-port") + "/vcpkg.spdx.json",
               R"JSON({"packages":[{"name":"test-port","licenseConcluded":"Apache-2.0"}]})JSON");

    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "test-port");
    CHECK_EQ(ev.license, std::string("Apache-2.0"));
    CHECK_EQ(ev.copyright_sha256, std::string(""));
    CHECK_EQ(ev.source, std::string("vcpkg.spdx.json"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 3. a port with a copyright but NO vcpkg.spdx.json: the license degrades to
//    NOASSERTION, but the hash is still honest evidence.
// ---------------------------------------------------------------------------
static void test_copyright_no_spdx() {
    std::string root = make_tmpdir();
    write_file(share_dir(root, "test-port") + "/copyright", "abc");

    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "test-port");
    CHECK_EQ(ev.license, std::string("NOASSERTION"));
    CHECK_EQ(ev.copyright_sha256, std::string(k_sha256_abc));
    CHECK_EQ(ev.source, std::string("none"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 4. an absent port: every field degrades honestly, nothing is fabricated.
// ---------------------------------------------------------------------------
static void test_absent_port() {
    std::string root = make_tmpdir();
    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "ghost");
    CHECK_EQ(ev.name, std::string("ghost"));
    CHECK_EQ(ev.license, std::string("NOASSERTION"));
    CHECK_EQ(ev.copyright_sha256, std::string(""));
    CHECK_EQ(ev.source, std::string("none"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 5. THE PORT-PACKAGE LAW: the spdx document carries the binary package
//    ("<name>:<triplet>") and the upstream (its own repo name) beside the
//    port — each with a DIFFERENT licenseConcluded. Only the package named
//    exactly the port is the port; mistaking another surfaces a wrong license.
// ---------------------------------------------------------------------------
static void test_port_package_law() {
    std::string root = make_tmpdir();
    write_file(share_dir(root, "test-port") + "/vcpkg.spdx.json",
               R"JSON({"packages":[{"name":"test-port:x64-linux","versionInfo":"deadbeef","licenseConcluded":"WRONG-BINARY"},{"name":"upstream/repo","licenseConcluded":"WRONG-UPSTREAM"},{"name":"test-port","versionInfo":"1.0.0","licenseConcluded":"MIT"}]})JSON");

    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "test-port");
    CHECK_EQ(ev.license, std::string("MIT"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 6. a compound SPDX expression rides VERBATIM (the real world: glib's
//    "(LGPL-2.1-only OR MPL-1.1) AND LGPL-2.1-or-later", sdl3's four-way AND).
// ---------------------------------------------------------------------------
static void test_compound_expression() {
    std::string root = make_tmpdir();
    write_file(share_dir(root, "test-port") + "/vcpkg.spdx.json",
               R"JSON({"packages":[{"name":"test-port","licenseConcluded":"(Apache-2.0 OR MIT) AND BSD-3-Clause"}]})JSON");

    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "test-port");
    CHECK_EQ(ev.license, std::string("(Apache-2.0 OR MIT) AND BSD-3-Clause"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 7. THE TOTALITY LAW: a malformed vcpkg.spdx.json degrades to NOASSERTION —
//    bad evidence never crashes the extractor, never throws.
// ---------------------------------------------------------------------------
static void test_malformed_spdx() {
    std::string root = make_tmpdir();
    write_file(share_dir(root, "test-port") + "/vcpkg.spdx.json",
               R"JSON({"packages": [ this is not valid json )JSON");
    write_file(share_dir(root, "test-port") + "/copyright", "abc");

    auto ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir(root),
                                                        "x64-linux", "test-port");
    CHECK_EQ(ev.license, std::string("NOASSERTION"));
    CHECK_EQ(ev.copyright_sha256, std::string(k_sha256_abc)); // the hash channel is independent
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 8-13. THE NATIVE (path/git) CHANNEL — the drawn spec's next extractor
//       source: a native vcpm package's OWN vcpm.json "license", falling back
//       to deterministic SPDX header detection on LICENSE / COPYING, or
//       "NOASSERTION" when nothing states a license.
// ---------------------------------------------------------------------------

static std::string pkg_dir(const std::string& root) {
    return root + "/pkg";
}

// 8. the package's vcpm.json carries "license" — that's the evidence.
static void test_native_vcpm_json() {
    std::string root = make_tmpdir();
    write_file(pkg_dir(root) + "/vcpm.json",
               R"JSON({"name":"pkg","license":"Apache-2.0","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON");
    auto ev = vcpm::licenses::from_native_package(pkg_dir(root), "pkg");
    CHECK_EQ(ev.name, std::string("pkg"));
    CHECK_EQ(ev.license, std::string("Apache-2.0"));
    CHECK_EQ(ev.source, std::string("vcpm.json"));
    fs::remove_all(root);
}

// 9. no vcpm.json license; the LICENSE file's SPDX header is the evidence.
static void test_native_spdx_header_license() {
    std::string root = make_tmpdir();
    write_file(pkg_dir(root) + "/LICENSE",
               "Some license text.\nSPDX-License-Identifier: MIT\nMore text.\n");
    auto ev = vcpm::licenses::from_native_package(pkg_dir(root), "pkg");
    CHECK_EQ(ev.license, std::string("MIT"));
    CHECK_EQ(ev.source, std::string("LICENSE"));
    fs::remove_all(root);
}

// 10. no LICENSE; the COPYING file's SPDX header is the evidence.
static void test_native_spdx_header_copying() {
    std::string root = make_tmpdir();
    write_file(pkg_dir(root) + "/COPYING",
               "SPDX-License-Identifier: BSD-3-Clause\n");
    auto ev = vcpm::licenses::from_native_package(pkg_dir(root), "pkg");
    CHECK_EQ(ev.license, std::string("BSD-3-Clause"));
    CHECK_EQ(ev.source, std::string("COPYING"));
    fs::remove_all(root);
}

// 11. nothing states a license: NOASSERTION, honestly.
static void test_native_noassertion() {
    std::string root = make_tmpdir();
    fs::create_directories(pkg_dir(root));
    auto ev = vcpm::licenses::from_native_package(pkg_dir(root), "pkg");
    CHECK_EQ(ev.license, std::string("NOASSERTION"));
    CHECK_EQ(ev.source, std::string("none"));
    fs::remove_all(root);
}

// 12. the manifest has NO "license": fall through to the SPDX header.
static void test_native_manifest_no_license_falls_through() {
    std::string root = make_tmpdir();
    write_file(pkg_dir(root) + "/vcpm.json",
               R"JSON({"name":"pkg","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON");
    write_file(pkg_dir(root) + "/LICENSE", "SPDX-License-Identifier: Zlib\n");
    auto ev = vcpm::licenses::from_native_package(pkg_dir(root), "pkg");
    CHECK_EQ(ev.license, std::string("Zlib"));
    CHECK_EQ(ev.source, std::string("LICENSE"));
    fs::remove_all(root);
}

// 13. the manifest's "license" is NOT a string: fall through (the schema's
//     string law is the manifest's; the extractor degrades, never crashes).
static void test_native_manifest_bad_license_falls_through() {
    std::string root = make_tmpdir();
    write_file(pkg_dir(root) + "/vcpm.json",
               R"JSON({"name":"pkg","license":42})JSON");
    write_file(pkg_dir(root) + "/LICENSE", "SPDX-License-Identifier: MIT\n");
    auto ev = vcpm::licenses::from_native_package(pkg_dir(root), "pkg");
    CHECK_EQ(ev.license, std::string("MIT"));
    CHECK_EQ(ev.source, std::string("LICENSE"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 14-17. THE SDK CHANNEL — the drawn spec's LAST extractor source: a vendor
//       SDK locator MAY declare an optional "license". The closed schema grows
//       that one known member (the V22-R6 exports precedent — the schema
//       refuses to launder the unknown, and now it accepts this one). The
//       extractor yields the declared license: for an SDK there is no
//       installed SPDX document to read — the locator's declaration IS the
//       evidence. Absent degrades to honest NOASSERTION (the honor law).
// ---------------------------------------------------------------------------

// The joined diagnostic text (house style — honesty is cheap).
static std::string diag(const vcpm::manifest::validation_result& vr) {
    std::string s;
    for (const auto& e : vr.errors) s += e.message + "; ";
    return s;
}

// 14. the schema accepts "license" on the locator and parses it through.
static void test_sdk_schema_license() {
    auto vr = vcpm::manifest::validate(R"JSON({
  "name": "sdkproj",
  "sdks": { "fakesdk": { "env": ["FAKESDK_ROOT"], "license": "MIT" } },
  "targets": {}
})JSON", "vcpm.json");
    CHECK_MSG(vr.ok, "a locator declaring \"license\" must validate, got: " +
                         diag(vr));
    CHECK_EQ(vr.manifest.sdks["fakesdk"].license, std::string("MIT"));
}

// 15. the extractor yields the locator's declared license.
static void test_sdk_extractor_license() {
    vcpm::manifest::sdk_spec spec;
    spec.license = "Apache-2.0";
    auto ev = vcpm::licenses::from_sdk_locator(spec, "fakesdk");
    CHECK_EQ(ev.name, std::string("fakesdk"));
    CHECK_EQ(ev.license, std::string("Apache-2.0"));
    CHECK_EQ(ev.source, std::string("sdk locator"));
}

// 16. a locator that declares NO license degrades to honest NOASSERTION.
static void test_sdk_extractor_no_license() {
    vcpm::manifest::sdk_spec spec; // license absent
    auto ev = vcpm::licenses::from_sdk_locator(spec, "fakesdk");
    CHECK_EQ(ev.license, std::string("NOASSERTION"));
    CHECK_EQ(ev.source, std::string("none"));
}

// 17. the closed-schema law: a PRESENT-BUT-EMPTY "license" dies, naming it.
static void test_sdk_schema_empty_license_dies() {
    auto vr = vcpm::manifest::validate(R"JSON({
  "name": "sdkproj",
  "sdks": { "fakesdk": { "license": "" } },
  "targets": {}
})JSON", "vcpm.json");
    CHECK_MSG(!vr.ok, "an empty locator \"license\" must die");
    bool names = false;
    for (const auto& e : vr.errors)
        if (e.message.find("\"license\"") != std::string::npos) names = true;
    CHECK_MSG(names, "the empty-license death names \"license\"");
}

// ---------------------------------------------------------------------------
// main — a pure library suite; the CLI binary is not consulted here.
// ---------------------------------------------------------------------------
int main() {
    test_full_port();
    test_spdx_no_copyright();
    test_copyright_no_spdx();
    test_absent_port();
    test_port_package_law();
    test_compound_expression();
    test_malformed_spdx();
    test_native_vcpm_json();
    test_native_spdx_header_license();
    test_native_spdx_header_copying();
    test_native_noassertion();
    test_native_manifest_no_license_falls_through();
    test_native_manifest_bad_license_falls_through();
    test_sdk_schema_license();
    test_sdk_extractor_license();
    test_sdk_extractor_no_license();
    test_sdk_schema_empty_license_dies();
    return harness::summary("test_v23_evidence");
}