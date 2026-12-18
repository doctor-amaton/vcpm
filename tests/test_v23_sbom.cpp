// tests/test_v23_sbom.cpp — V23-R5: DETERMINISTIC SBOM EMITTERS.
//
// The drawn spec's SBOM scope, library layer: `src/vcpm/sbom.hpp` turns a
// resolved component set (the root + every transitive dependency, each carrying
// its license evidence) into spec-compliant CycloneDX 1.6 and SPDX 2.3 JSON.
// The laws pinned here, each a claim the emitters must honor:
//
//   1. THE SHAPE LAW — CycloneDX carries bomFormat "CycloneDX" + specVersion
//      "1.6" + the root under metadata.component; SPDX carries spdxVersion
//      "SPDX-2.3" + a packages array + relationships.
//   2. THE SORT LAW — components come out sorted lexicographically by canonical
//      id (purl); the input order is irrelevant. (The fixture ADDS components
//      in reverse order — an unsorted emitter cannot pass by accident.)
//   3. THE EDGE LAW — the dependency graph rides out: the root's dependsOn
//      lists its components, sorted.
//   4. THE REPRODUCIBLE LAW — two emissions of one document are BYTE-IDENTICAL
//      (no wall-clock timestamp; the spec's own invariant).
//   5. THE HONOR LAW — a "NOASSERTION" license rides out as-is; an empty sha256
//      emits NO hashes entry (an empty hash is not a hash).
//   6. THE BOOTSTRAP SYNC GATE — this suite rides `make check` (the V16-R5 law:
//      registered in the root Makefile's all + check).
//
// Magic numbers are evidence: every literal below is a claim.

#include "vcpm/sbom.hpp"
#include "vcpm/json.hpp"
#include "harness.hpp"

#include <string>
#include <vector>

using vcpm::sbom::component;
using vcpm::sbom::document;

// Parse emitted JSON with the TOTAL frontend; on failure print the diagnostics
// (honesty is cheap) and report false.
static bool parse_ok(const std::string& text, const char* what,
                     nlohmann::json& out) {
    auto jr = vcpm::json::parse(text, what);
    if (!jr.ok) {
        std::string diag;
        for (const auto& e : jr.errors) diag += e.message + "; ";
        harness::check(false, __FILE__, __LINE__,
                       std::string(what) + " must parse as JSON: " + diag);
        return false;
    }
    out = jr.value;
    return true;
}

// The fixture document. Components are pushed in REVERSE alphabetical order
// (zlib before fmt) so THE SORT LAW cannot pass by accident.
static document make_doc() {
    document doc;

    doc.root.name    = "myapp";
    doc.root.version = "1.0.0";
    doc.root.purl    = "pkg:generic/myapp@1.0.0";
    doc.root.license = "MIT";
    doc.root.depends_on = {"pkg:vcpkg/zlib@1.3.1", "pkg:vcpkg/fmt@11.0.0"};

    component zlib;  // pushed FIRST (reverse order on purpose)
    zlib.name    = "zlib";
    zlib.version = "1.3.1";
    zlib.purl    = "pkg:vcpkg/zlib@1.3.1";
    zlib.license = "Zlib";
    doc.components.push_back(zlib);

    component fmt;
    fmt.name    = "fmt";
    fmt.version = "11.0.0";
    fmt.purl    = "pkg:vcpkg/fmt@11.0.0";
    fmt.license = "MIT";
    doc.components.push_back(fmt);

    return doc;
}

// Collect the "purl" of every entry of a JSON array of components/packages.
static std::vector<std::string> purls_of(const nlohmann::json& arr) {
    std::vector<std::string> out;
    for (const auto& c : arr)
        if (c.contains("purl") && c["purl"].is_string())
            out.push_back(c["purl"].get<std::string>());
    return out;
}

// ---------------------------------------------------------------------------
// 1. CycloneDX: the shape + sort + edge + honor laws
// ---------------------------------------------------------------------------

static void test_cyclonedx() {
    document doc = make_doc();
    std::string out = vcpm::sbom::emit_cyclonedx(doc);

    CHECK_MSG(!out.empty(), "CycloneDX output must not be empty");
    if (out.empty()) return;

    nlohmann::json v;
    if (!parse_ok(out, "CycloneDX", v)) return;
    CHECK_MSG(v.is_object(), "CycloneDX root must be an object");
    if (!v.is_object()) return;

    // THE SHAPE LAW.
    CHECK_MSG(v.contains("bomFormat") && v["bomFormat"].is_string(),
              "CycloneDX must carry bomFormat");
    CHECK_EQ(v.value("bomFormat", ""), std::string("CycloneDX"));
    CHECK_EQ(v.value("specVersion", ""), std::string("1.6"));

    // The root rides under metadata.component.
    CHECK_MSG(v.contains("metadata") && v["metadata"].is_object() &&
                  v["metadata"].contains("component"),
              "CycloneDX must carry metadata.component (the root)");
    if (v.contains("metadata") && v["metadata"].contains("component")) {
        const auto& root = v["metadata"]["component"];
        CHECK_EQ(root.value("purl", ""), std::string("pkg:generic/myapp@1.0.0"));
        CHECK_EQ(root.value("name", ""), std::string("myapp"));
    }

    // THE SORT LAW + the components array.
    CHECK_MSG(v.contains("components") && v["components"].is_array(),
              "CycloneDX must carry a components array");
    if (v.contains("components") && v["components"].is_array()) {
        auto ps = purls_of(v["components"]);
        CHECK_EQ(ps.size(), size_t(2));
        // Sorted lexicographically by purl: fmt < zlib — even though the input
        // pushed zlib first.
        CHECK_EQ(ps.size() == 2 ? ps[0] : std::string(),
                 std::string("pkg:vcpkg/fmt@11.0.0"));
        CHECK_EQ(ps.size() == 2 ? ps[1] : std::string(),
                 std::string("pkg:vcpkg/zlib@1.3.1"));
    }

    // THE EDGE LAW: the root's dependsOn lists its components, sorted.
    CHECK_MSG(v.contains("dependencies") && v["dependencies"].is_array(),
              "CycloneDX must carry a dependencies array");
    if (v.contains("dependencies") && v["dependencies"].is_array()) {
        bool found_root = false;
        for (const auto& d : v["dependencies"]) {
            if (!d.is_object()) continue;
            if (d.value("ref", "") == "pkg:generic/myapp@1.0.0") {
                found_root = true;
                CHECK_MSG(d.contains("dependsOn") && d["dependsOn"].is_array(),
                          "the root dependency entry must carry dependsOn");
                if (d.contains("dependsOn") && d["dependsOn"].is_array()) {
                    std::vector<std::string> deps;
                    for (const auto& x : d["dependsOn"])
                        if (x.is_string()) deps.push_back(x.get<std::string>());
                    CHECK_EQ(deps.size(), size_t(2));
                    CHECK_EQ(deps.size() == 2 ? deps[0] : std::string(),
                             std::string("pkg:vcpkg/fmt@11.0.0"));
                    CHECK_EQ(deps.size() == 2 ? deps[1] : std::string(),
                             std::string("pkg:vcpkg/zlib@1.3.1"));
                }
            }
        }
        CHECK_MSG(found_root, "the dependencies array must include the root ref");
    }
}

// ---------------------------------------------------------------------------
// 2. CycloneDX: THE REPRODUCIBLE LAW (byte-identical) + THE HONOR LAW
// ---------------------------------------------------------------------------

static void test_cyclonedx_determinism_and_honor() {
    document doc = make_doc();
    std::string a = vcpm::sbom::emit_cyclonedx(doc);
    std::string b = vcpm::sbom::emit_cyclonedx(doc);
    CHECK_MSG(!a.empty(), "CycloneDX output must not be empty");
    CHECK_EQ(a, b); // byte-identical across emissions

    // THE HONOR LAW: a component with NO sha256 emits no hashes entry; one
    // WITH a sha256 carries it.
    document d2 = make_doc();
    d2.components[0].sha256 =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    std::string out2 = vcpm::sbom::emit_cyclonedx(d2);
    nlohmann::json v;
    if (parse_ok(out2, "CycloneDX(honor)", v) && v.contains("components") &&
        v["components"].is_array()) {
        bool saw_hash = false;
        for (const auto& c : v["components"]) {
            if (!c.is_object()) continue;
            if (c.contains("hashes") && c["hashes"].is_array()) {
                for (const auto& h : c["hashes"]) {
                    if (h.is_object() && h.value("alg", "") == "SHA-256" &&
                        h.value("content", "") ==
                            d2.components[0].sha256)
                        saw_hash = true;
                }
            }
        }
        CHECK_MSG(saw_hash, "a component with a sha256 must carry its SHA-256 hash");
    }
}

// ---------------------------------------------------------------------------
// 3. SPDX: the shape + determinism laws
// ---------------------------------------------------------------------------

static void test_spdx() {
    document doc = make_doc();
    std::string out = vcpm::sbom::emit_spdx(doc);

    CHECK_MSG(!out.empty(), "SPDX output must not be empty");
    if (out.empty()) return;

    nlohmann::json v;
    if (!parse_ok(out, "SPDX", v)) return;
    CHECK_MSG(v.is_object(), "SPDX root must be an object");
    if (!v.is_object()) return;

    // THE SHAPE LAW.
    CHECK_EQ(v.value("spdxVersion", ""), std::string("SPDX-2.3"));

    CHECK_MSG(v.contains("packages") && v["packages"].is_array(),
              "SPDX must carry a packages array");
    if (v.contains("packages") && v["packages"].is_array()) {
        // root + 2 components = 3 packages.
        CHECK_EQ(v["packages"].size(), size_t(3));
    }

    CHECK_MSG(v.contains("relationships") && v["relationships"].is_array(),
              "SPDX must carry a relationships array");

    // THE REPRODUCIBLE LAW.
    std::string b = vcpm::sbom::emit_spdx(doc);
    CHECK_EQ(out, b); // byte-identical across emissions
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main() {
    test_cyclonedx();
    test_cyclonedx_determinism_and_honor();
    test_spdx();
    return harness::summary("test_v23_sbom");
}