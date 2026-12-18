// tests/test_v23_sbom_and_add.cpp — V23: DEPENDENCY MUTATOR (`vcpm add`),
// DETERMINISTIC SBOM & LICENSE COMPLIANCE.
//
// WHY THIS MILESTONE EXISTS (the drawn spec): corporate, automotive, medical,
// and defense C++ teams cannot adopt a build tool without reproducible SBOM
// generation and automated copyleft compliance (EU CRA / NTIA minimum
// elements). Unlike post-build scanners that GUESS from binary strings, vcpm
// already owns the exact resolved V21 transitive graph, the vcpm.lock commit
// SHAs, and the vcpkg port metadata — so deterministic CycloneDX/SPDX
// emission and pre-install license gating are exact BY CONSTRUCTION.
//
// ---------------------------------------------------------------------------
// V23-R1 — THE `license` / `licensePolicy` SCHEMA (the foundation).
// ---------------------------------------------------------------------------
// Every later rung (the `add` pre-check, the evidence extractor, the SBOM
// emitters, the --check-licenses gate) reads these two fields. Without the
// schema there is nothing to gate, nothing to emit, nothing to pre-check —
// so the schema lands first, as its own closed-shape rung. The laws pinned
// here, each a claim the implementation must honor:
//
//   1. THE OPTIONAL-STRING LAW — top-level "license" is an OPTIONAL SPDX
//      expression string. Absent = undeclared (legal); present-but-not-a-
//      string dies at parse naming the field (the closed-schema law).
//   2. THE CLOSED-POLICY LAW — top-level "licensePolicy" is an OPTIONAL
//      object with a CLOSED member set: allow (glob array), deny (glob
//      array), allowUnknown (bool), ignoreDevDeps (bool). Present-but-not-
//      an-object dies; an UNKNOWN member dies naming the offender (the
//      V22-R6 exports precedent: the schema refuses to launder the unknown);
//      a wrong-typed member dies naming the member.
//   3. THE GLOB-SHAPE LAW — every "allow"/"deny" element is a non-empty
//      string (a glob pattern). A non-string or empty element dies.
//   4. THE BOOL LAW — "allowUnknown"/"ignoreDevDeps" are booleans; anything
//      else dies.
//   5. THE CLI SURFACE LAW — `vcpm validate` enforces the same deaths the
//      in-process validate() does (the schema is the schema, wherever it is
//      consulted).
//   6. THE BOOTSTRAP SYNC GATE — this suite rides `make check` (the V16-R5
//      law: registered in the root Makefile's all + check).
//
// Magic numbers are evidence: every literal below is a claim.

#include "vcpm/manifest.hpp"
#include "vcpm/json.hpp"
#include "harness.hpp"

#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])

struct proc_result {
    int code;
    std::string out; // stdout+stderr merged
};

static proc_result run(const std::string& cmdline) {
    std::string full = cmdline + " 2>&1";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return {-1, "<popen failed>"};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    return {code, out};
}

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v23sbom-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

// The manifest-level die: !ok AND some diagnostic names the QUOTED field. The
// quotes matter: `"license"` is NOT a substring of `"licensePolicy"` (the
// closing quote after "license" is absent there), so the two fields are told
// apart without a special case — the offender is named, not merely counted.
static bool dies_naming_field(const std::string& manifest_text,
                              const std::string& field) {
    auto vr = vcpm::manifest::validate(manifest_text, "vcpm.json");
    if (vr.ok) return false;
    const std::string quoted = "\"" + field + "\"";
    for (const auto& e : vr.errors)
        if (contains(e.message, quoted)) return true;
    return false;
}

// The joined diagnostic text (for the failure messages — honesty is cheap).
static std::string diag(const vcpm::manifest::validation_result& vr) {
    std::string s;
    for (const auto& e : vr.errors) s += e.message + "; ";
    return s;
}

// ---------------------------------------------------------------------------
// 1. the optional-string law: "license"
// ---------------------------------------------------------------------------

static void test_license_schema() {
    // ABSENT is legal — the field never appears uninvited.
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "vcpm.json")
                  .ok,
              "a manifest WITHOUT \"license\" must validate (the field is optional)");

    // PRESENT-AND-A-STRING validates, and the value survives the parse.
    {
        auto vr = vcpm::manifest::validate(
            R"JSON({"name":"f","license":"MIT","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
            "vcpm.json");
        CHECK_MSG(vr.ok, "a string \"license\" must validate, got: " + diag(vr));
        CHECK_EQ(vr.manifest.license, std::string("MIT"));
    }

    // A compound SPDX expression is still just a string at this rung (full
    // SPDX grammar is the evidence-extractor's concern, not the schema shape).
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","license":"Apache-2.0 OR MIT","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "vcpm.json")
                  .ok,
              "a compound SPDX expression string must validate");

    // PRESENT-BUT-NOT-A-STRING dies naming the field.
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","license":42,"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "license"),
              "non-string \"license\" must die naming the field");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","license":["MIT"],"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "license"),
              "array \"license\" must die naming the field");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","license":{"spdx":"MIT"},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "license"),
              "object \"license\" must die naming the field");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","license":null,"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "license"),
              "null \"license\" must die naming the field");
}

// ---------------------------------------------------------------------------
// 2. the closed-policy law: "licensePolicy"
// ---------------------------------------------------------------------------

static void test_license_policy_schema() {
    // ABSENT is legal.
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "vcpm.json")
                  .ok,
              "a manifest WITHOUT \"licensePolicy\" must validate");

    // The spec's own example: deny globs + allowUnknown.
    {
        auto vr = vcpm::manifest::validate(
            R"JSON({"name":"f","license":"MIT","licensePolicy":{"deny":["GPL-*","AGPL-*","SSPL-*"],"allowUnknown":false},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
            "vcpm.json");
        CHECK_MSG(vr.ok, "the spec's licensePolicy example must validate, got: " + diag(vr));
        CHECK_MSG(vr.manifest.license_policy.has_policy,
                  "licensePolicy must be marked present");
        CHECK_EQ(vr.manifest.license_policy.deny.size(), size_t(3));
        CHECK_EQ(vr.manifest.license_policy.allowUnknown, false);
    }

    // The full member set validates.
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","licensePolicy":{"allow":["MIT","Apache-2.0"],"deny":["GPL-*"],"allowUnknown":true,"ignoreDevDeps":true},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "vcpm.json")
                  .ok,
              "a full licensePolicy (allow+deny+allowUnknown+ignoreDevDeps) must validate");

    // An EMPTY licensePolicy object validates (all members optional).
    CHECK_MSG(vcpm::manifest::validate(
                  R"JSON({"name":"f","licensePolicy":{},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "vcpm.json")
                  .ok,
              "an empty licensePolicy object must validate");

    // PRESENT-BUT-NOT-OBJECT dies naming the field.
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":["GPL-*"],"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "licensePolicy"),
              "array \"licensePolicy\" must die naming the field");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":"strict","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "licensePolicy"),
              "string \"licensePolicy\" must die naming the field");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":42,"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "licensePolicy"),
              "number \"licensePolicy\" must die naming the field");

    // THE CLOSED MEMBER SET: an unknown member dies naming the offender (the
    // V22-R6 exports precedent — the schema refuses to launder the unknown).
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"copyleft":true},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "copyleft"),
              "unknown licensePolicy member \"copyleft\" must die naming it");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"deny":["MIT"],"allowlist":["MIT"]},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "allowlist"),
              "unknown member \"allowlist\" must die naming it alongside a legal one");

    // THE GLOB-SHAPE LAW: allow/deny are arrays of non-empty strings.
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"deny":"GPL-*"},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "deny"),
              "non-array \"deny\" must die");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"allow":"MIT"},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "allow"),
              "non-array \"allow\" must die");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"deny":[42]},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "deny"),
              "non-string \"deny\" element must die");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"allow":[""]},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "allow"),
              "empty-string glob element must die");

    // THE BOOL LAW: allowUnknown/ignoreDevDeps are booleans.
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"allowUnknown":"false"},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "allowUnknown"),
              "non-bool \"allowUnknown\" must die");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"f","licensePolicy":{"ignoreDevDeps":1},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "ignoreDevDeps"),
              "non-bool \"ignoreDevDeps\" must die");
}

// ---------------------------------------------------------------------------
// 3. the CLI surface law: `vcpm validate` enforces the same deaths
// ---------------------------------------------------------------------------

static void test_cli_validate() {
    std::string root = make_tmpdir();
    // a good manifest validates clean
    write_file(root + "/vcpm.json",
               R"JSON({"name":"f","license":"MIT","licensePolicy":{"deny":["GPL-*"]},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON");
    auto good = run("cd '" + root + "' && '" + g_vcpm + "' validate vcpm.json");
    CHECK_MSG(good.code == 0, "vcpm validate must accept a legal licensePolicy, got: " + good.out);

    // an unknown policy member dies naming the offender
    write_file(root + "/vcpm.json",
               R"JSON({"name":"f","licensePolicy":{"copyleft":true},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON");
    auto bad = run("cd '" + root + "' && '" + g_vcpm + "' validate vcpm.json");
    CHECK_MSG(bad.code != 0 && contains(bad.out, "copyleft"),
              "vcpm validate must die naming the unknown member, got: " + bad.out);

    // a non-string license dies naming the field
    write_file(root + "/vcpm.json",
               R"JSON({"name":"f","license":42,"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON");
    auto bad2 = run("cd '" + root + "' && '" + g_vcpm + "' validate vcpm.json");
    CHECK_MSG(bad2.code != 0 && contains(bad2.out, "license"),
              "vcpm validate must die naming the non-string license, got: " + bad2.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R6 — THE `vcpm sbom` CLI: fill the document model from the resolved
// graph + license evidence, emit deterministic CycloneDX/SPDX.
// ---------------------------------------------------------------------------
// The R5 emitters (src/vcpm/sbom.hpp) are pure functions over a document
// model. THIS rung wires them to the CLI: `vcpm sbom` reads the project's
// vcpm.json + vcpm.lock, collects each dep's license evidence (licenses.hpp's
// channels), fills the document, and emits. The laws pinned here, each a claim:
//
//   1. THE COMMAND LAW — `vcpm sbom` is a RECOGNIZED command (not "unknown
//      command"); --format cyclonedx|spdx selects the emitter (default
//      cyclonedx); --out <path> writes the file (absent = stdout).
//   2. THE ROOT LAW — the root component reflects the manifest (name, version,
//      license, purl pkg:generic/<name>@<version>); every top-level dep rides
//      as a component AND in the root's dependsOn.
//   3. THE EVIDENCE LAW — a vcpkg port's license comes from the installed
//      vcpkg.spdx.json (the vcpkg channel); a dep with NO evidence degrades to
//      NOASSERTION (the honor law) — never a fabrication, never a crash.
//   4. THE REPRODUCIBLE LAW — two emissions of one document are BYTE-IDENTICAL
//      (no wall-clock timestamp; the spec's own invariant).
//   5. THE FORMAT LAW — an unknown --format dies nonzero, naming the offender.
//
// Magic numbers are evidence: every literal below is a claim.

// A hermetic SBOM project: a manifest (root + one vcpkg dep), a lock pinning
// the dep, and a FAKE installed vcpkg port. The triplet dir needs an include/
// or lib/ subdir to COUNT as a triplet (scan_triplets's structural rule), so
// the fixture creates one — evidence, not decoration.
static std::string make_sbom_project() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json",
               R"JSON({"name":"myapp","version":"1.0.0","license":"MIT","targets":{"app":{"type":"app","src":["main.cpp"]}},"deps":{"fmt":"^11.0.0"}})JSON");
    write_file(root + "/vcpm.lock",
               R"JSON({"lockfileVersion":1,"dependencies":{"fmt":"11.0.0"}})JSON");
    // The fake installed port: share/fmt/vcpkg.spdx.json carries vcpkg's own
    // conclusion (licenseConcluded MIT). The include/ subdir makes x64-linux
    // count as a triplet.
    fs::create_directories(root + "/.dependencies/installed/x64-linux/include");
    write_file(root + "/.dependencies/installed/x64-linux/share/fmt/vcpkg.spdx.json",
               R"JSON({"packages":[{"name":"fmt","licenseConcluded":"MIT"}]})JSON");
    return root;
}

// Parse the CLI's merged stdout+stderr as JSON; on failure print the
// diagnostics (honesty is cheap) and report false.
static bool sbom_json(const std::string& text, const char* what,
                      nlohmann::json& out) {
    auto jr = vcpm::json::parse(text, what);
    if (!jr.ok) {
        std::string diag;
        for (const auto& e : jr.errors) diag += e.message + "; ";
        std::printf("  (%s failed to parse: %s)\n", what, diag.c_str());
        return false;
    }
    out = jr.value;
    return true;
}

// The CycloneDX license shape the R5 emitter produces: licenses[0].license.id.
static std::string cdx_license_id(const nlohmann::json& c) {
    if (!c.contains("licenses") || !c["licenses"].is_array() ||
        c["licenses"].empty() || !c["licenses"][0].is_object())
        return "";
    const auto& e = c["licenses"][0];
    if (!e.contains("license") || !e["license"].is_object()) return "";
    return e["license"].value("id", std::string(""));
}

// ---------------------------------------------------------------------------
// R6.1 — THE COMMAND + ROOT + EVIDENCE + EDGE LAWS (CycloneDX, stdout)
// ---------------------------------------------------------------------------

static void test_sbom_cli_cyclonedx() {
    std::string root = make_sbom_project();
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format cyclonedx");
    CHECK_MSG(r.code == 0, "vcpm sbom --format cyclonedx must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }

    nlohmann::json v;
    if (!sbom_json(r.out, "sbom(cdx)", v)) { fs::remove_all(root); return; }

    // THE SHAPE LAW (CycloneDX).
    CHECK_EQ(v.value("bomFormat", std::string("")), std::string("CycloneDX"));
    CHECK_EQ(v.value("specVersion", std::string("")), std::string("1.6"));

    // THE ROOT LAW: the root component reflects the manifest.
    CHECK_MSG(v.contains("metadata") && v["metadata"].is_object() &&
                  v["metadata"].contains("component"),
              "CycloneDX must carry metadata.component (the root)");
    if (v.contains("metadata") && v["metadata"].contains("component")) {
        const auto& rc = v["metadata"]["component"];
        CHECK_EQ(rc.value("name", std::string("")), std::string("myapp"));
        CHECK_EQ(rc.value("version", std::string("")), std::string("1.0.0"));
        CHECK_EQ(rc.value("purl", std::string("")),
                 std::string("pkg:generic/myapp@1.0.0"));
        // THE HONOR LAW: the root's declared MIT license rides (stated ->
        // reported).
        CHECK_EQ(cdx_license_id(rc), std::string("MIT"));
    }

    // THE EVIDENCE LAW: fmt rides as a component carrying the installed
    // port's SPDX conclusion (MIT), with the vcpkg purl.
    CHECK_MSG(v.contains("components") && v["components"].is_array(),
              "CycloneDX must carry a components array");
    bool found_fmt = false;
    if (v.contains("components") && v["components"].is_array()) {
        for (const auto& c : v["components"]) {
            if (!c.is_object() || c.value("name", std::string("")) != "fmt")
                continue;
            found_fmt = true;
            CHECK_EQ(c.value("purl", std::string("")),
                     std::string("pkg:vcpkg/fmt@11.0.0"));
            CHECK_EQ(cdx_license_id(c), std::string("MIT"));
        }
    }
    CHECK_MSG(found_fmt, "components must include the declared dep fmt");

    // THE EDGE LAW: the root's dependsOn lists fmt's purl.
    bool found_root_edge = false;
    if (v.contains("dependencies") && v["dependencies"].is_array()) {
        for (const auto& d : v["dependencies"]) {
            if (!d.is_object()) continue;
            if (d.value("ref", std::string("")) != "pkg:generic/myapp@1.0.0")
                continue;
            found_root_edge = true;
            bool saw_fmt = false;
            if (d.contains("dependsOn") && d["dependsOn"].is_array())
                for (const auto& x : d["dependsOn"])
                    if (x.is_string() &&
                        x.get<std::string>() == "pkg:vcpkg/fmt@11.0.0")
                        saw_fmt = true;
            CHECK_MSG(saw_fmt, "the root's dependsOn must list fmt's purl");
        }
    }
    CHECK_MSG(found_root_edge, "dependencies must include the root ref");

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.2 — THE REPRODUCIBLE LAW: two emissions are byte-identical.
// ---------------------------------------------------------------------------

static void test_sbom_cli_determinism() {
    std::string root = make_sbom_project();
    auto a = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format cyclonedx");
    auto b = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format cyclonedx");
    CHECK_EQ(a.code, 0);
    CHECK_EQ(b.code, 0);
    CHECK_EQ(a.out, b.out); // byte-identical across runs
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.3 — THE FORMAT LAW: --format spdx selects the SPDX emitter.
// ---------------------------------------------------------------------------

static void test_sbom_cli_spdx() {
    std::string root = make_sbom_project();
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format spdx");
    CHECK_MSG(r.code == 0, "vcpm sbom --format spdx must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }

    nlohmann::json v;
    if (!sbom_json(r.out, "sbom(spdx)", v)) { fs::remove_all(root); return; }
    CHECK_EQ(v.value("spdxVersion", std::string("")), std::string("SPDX-2.3"));
    CHECK_MSG(v.contains("packages") && v["packages"].is_array(),
              "SPDX must carry a packages array");
    if (v.contains("packages") && v["packages"].is_array())
        CHECK_EQ(v["packages"].size(), size_t(2)); // root + fmt
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.4 — --out writes the SBOM to the named file (not stdout).
// ---------------------------------------------------------------------------

static void test_sbom_cli_out() {
    std::string root = make_sbom_project();
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' sbom --out sbom.cdx.json --format cyclonedx");
    CHECK_MSG(r.code == 0, "vcpm sbom --out must exit 0, got: " + r.out);
    CHECK_MSG(fs::exists(root + "/sbom.cdx.json"),
              "--out must write the SBOM to the named file");
    if (fs::exists(root + "/sbom.cdx.json")) {
        std::ifstream in(root + "/sbom.cdx.json", std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        nlohmann::json v;
        if (sbom_json(ss.str(), "sbom(--out)", v))
            CHECK_EQ(v.value("bomFormat", std::string("")),
                     std::string("CycloneDX"));
    }
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.5 — the default format is CycloneDX (no --format).
// ---------------------------------------------------------------------------

static void test_sbom_cli_default_format() {
    std::string root = make_sbom_project();
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom");
    CHECK_MSG(r.code == 0, "vcpm sbom (no --format) must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    nlohmann::json v;
    if (!sbom_json(r.out, "sbom(default)", v)) { fs::remove_all(root); return; }
    CHECK_EQ(v.value("bomFormat", std::string("")), std::string("CycloneDX"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.6 — THE HONOR LAW: a declared dep with NO evidence degrades to
// NOASSERTION (never a fabrication, never a crash). No lock, no .dependencies.
// ---------------------------------------------------------------------------

static void test_sbom_cli_honor() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json",
               R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"fmt":"^11.0.0"}})JSON");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format spdx");
    CHECK_MSG(r.code == 0,
              "sbom must succeed with no install (honest degrade), got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    nlohmann::json v;
    if (!sbom_json(r.out, "sbom(honor)", v)) { fs::remove_all(root); return; }
    bool found_fmt = false;
    if (v.contains("packages") && v["packages"].is_array())
        for (const auto& p : v["packages"]) {
            if (!p.is_object() || p.value("name", std::string("")) != "fmt")
                continue;
            found_fmt = true;
            CHECK_EQ(p.value("licenseConcluded", std::string("")),
                     std::string("NOASSERTION"));
        }
    CHECK_MSG(found_fmt, "the declared dep must still ride as a component");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.7 — THE EVIDENCE LAW (native channel): a path dep's license comes from
// the package's OWN vcpm.json (the native channel, licenses.hpp R3).
// ---------------------------------------------------------------------------

static void test_sbom_cli_path_dep() {
    std::string root = make_tmpdir();
    // The path package: a sibling dir carrying its own license declaration.
    write_file(root + "/libpkg/vcpm.json",
               R"JSON({"name":"libpkg","version":"0.2.0","license":"Apache-2.0","targets":{"l":{"type":"lib","linkage":"static","src":["p.cpp"]}}})JSON");
    write_file(root + "/vcpm.json",
               R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"libpkg":{"path":"libpkg"}}})JSON");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format spdx");
    CHECK_MSG(r.code == 0,
              "sbom must read a path dep's license, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    nlohmann::json v;
    if (!sbom_json(r.out, "sbom(path)", v)) { fs::remove_all(root); return; }
    bool found = false;
    if (v.contains("packages") && v["packages"].is_array())
        for (const auto& p : v["packages"]) {
            if (!p.is_object() || p.value("name", std::string("")) != "libpkg")
                continue;
            found = true;
            CHECK_EQ(p.value("licenseConcluded", std::string("")),
                     std::string("Apache-2.0"));
        }
    CHECK_MSG(found, "the path dep must ride as a component");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R6.8 — THE FORMAT LAW: an unknown --format dies nonzero, and the death is
// about the FORMAT (sbom is a recognized verb — not "unknown command").
// ---------------------------------------------------------------------------

static void test_sbom_cli_bad_format() {
    std::string root = make_sbom_project();
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --format bogus");
    CHECK_MSG(r.code != 0, "an unknown --format must die nonzero");
    CHECK_MSG(!contains(r.out, "unknown command"),
              "sbom must be a RECOGNIZED command (the death is about the "
              "format, not a missing verb)");
    CHECK_MSG(contains(r.out, "bogus") || contains(r.out, "format"),
              "the death must name the bad format");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R7 — THE `vcpm sbom --check-licenses` COPYLEFT GATE.
// ---------------------------------------------------------------------------
// The licensePolicy (R1) and the evidence channels (R2–R6) are live; the gate
// is composition: evaluate each dep's license against the policy. THE FAILURE
// MODES (the manifest's own words): an explicit deny match, OR an unknown
// license when allowUnknown is explicitly false. THE HONOR LAW: NOASSERTION is
// "unknown"; a policy that says NOTHING about it (allowUnknown absent/true)
// does not forbid it. A clean graph passes.
//
// Magic numbers are evidence: every literal below is a claim.

// A hermetic gate project: a manifest carrying `policy_json` as its
// licensePolicy, one vcpkg dep, a lock pinning it, and an installed port whose
// vcpkg.spdx.json concludes `license`.
static std::string make_gate_project(const std::string& policy_json,
                                     const std::string& dep_name,
                                     const std::string& license) {
    std::string root = make_tmpdir();
    // Build the fixture with nlohmann — the partial raw-string concatenation
    // this replaces let a stray delimiter swallow the arguments as literal
    // text (the unused-parameter warning was the tell).
    nlohmann::json manifest;
    manifest["name"] = "myapp";
    manifest["licensePolicy"] = nlohmann::json::parse(policy_json);
    nlohmann::json target;
    target["type"] = "app";
    target["src"] = nlohmann::json::array();
    target["src"].push_back("x.cpp");
    manifest["targets"]["t"] = target;
    manifest["deps"][dep_name] = "^1.0";
    write_file(root + "/vcpm.json", manifest.dump());

    nlohmann::json lock;
    lock["lockfileVersion"] = 1;
    lock["dependencies"][dep_name] = "1.0";
    write_file(root + "/vcpm.lock", lock.dump());

    fs::create_directories(root + "/.dependencies/installed/x64-linux/include");
    nlohmann::json pkg;
    pkg["name"] = dep_name;
    pkg["licenseConcluded"] = license;
    nlohmann::json spdx;
    spdx["packages"] = nlohmann::json::array();
    spdx["packages"].push_back(pkg);
    write_file(root + "/.dependencies/installed/x64-linux/share/" + dep_name +
                   "/vcpkg.spdx.json",
               spdx.dump());
    return root;
}

// ---------------------------------------------------------------------------
// R7.1 — THE DENY LAW: a dep whose license matches a deny glob dies nonzero,
// naming the dep and its license (the provenance chain).
// ---------------------------------------------------------------------------

static void test_sbom_check_licenses_denied() {
    std::string root = make_gate_project(R"JSON({"deny":["GPL-*"]})JSON",
                                         "gpldep", "GPL-3.0-only");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code != 0,
              "a denied GPL dep must die nonzero, got: " + r.out);
    CHECK_MSG(contains(r.out, "gpldep"),
              "the death must name the offending dep");
    CHECK_MSG(contains(r.out, "GPL-3.0-only"),
              "the death must name the license");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R7.2 — a clean graph (MIT, policy denies GPL-*) passes.
// ---------------------------------------------------------------------------

static void test_sbom_check_licenses_clean() {
    std::string root = make_gate_project(R"JSON({"deny":["GPL-*"]})JSON",
                                         "mitdep", "MIT");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code == 0,
              "a clean MIT graph must pass the gate, got: " + r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R7.3 — THE STRICT-UNKNOWN LAW: allowUnknown:false forbids an unknown
// (NOASSERTION) license — the dep has no installed port, so there is no
// evidence.
// ---------------------------------------------------------------------------

static void test_sbom_check_licenses_unknown_strict() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json",
               R"JSON({"name":"myapp","licensePolicy":{"allowUnknown":false},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"mystery":"^1.0"}})JSON");
    write_file(root + "/vcpm.lock",
               R"JSON({"lockfileVersion":1,"dependencies":{"mystery":"1.0"}})JSON");
    // NO .dependencies/ -> the dep degrades to NOASSERTION.
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code != 0,
              "allowUnknown:false must forbid an unknown license, got: " + r.out);
    CHECK_MSG(contains(r.out, "mystery"),
              "the death must name the unknown dep");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R7.4 — THE LENIENT-UNKNOWN LAW: allowUnknown ABSENT (default true) does NOT
// forbid an unknown license — the gate fails only on an explicit deny match.
// ---------------------------------------------------------------------------

static void test_sbom_check_licenses_unknown_lenient() {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json",
               R"JSON({"name":"myapp","licensePolicy":{"deny":["GPL-*"]},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"mystery":"^1.0"}})JSON");
    write_file(root + "/vcpm.lock",
               R"JSON({"lockfileVersion":1,"dependencies":{"mystery":"1.0"}})JSON");
    // NO .dependencies/ -> NOASSERTION, but allowUnknown is absent (true) -> OK.
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code == 0,
              "allowUnknown absent must NOT forbid an unknown license, got: " +
                  r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R12 — THE TRANSITIVE PROVENANCE CHAIN: the gate walks the RESOLVED
// graph — the lock's git-pin edges AND `.dependencies/vcpm-graph.json`, the
// vcpkg channel's depend-info closure cached at install — and names the FULL
// chain for a BURIED violation: `myapp -> mid -> gpl`. A copyleft dep two
// edges down is still copyleft; the honor law does not stop at the top level.
// ---------------------------------------------------------------------------
// THE GRAPH CACHE: vcpm's normalized depend-info closure. Styled after the
// lock ({"graphVersion":N, "packages":{...}}); each package carries its
// resolved version, its license, and its outgoing dep names. Written at
// install (R13); read here, hand-crafted in the fixture.

// A transitive fixture: mid (MIT, top-level vcpkg dep) -> buried (one edge
// down, named only by the graph cache, license `buried_license`). The
// installed tree carries mid's own SPDX document; the cache carries the
// closure. Default buried_license is GPL-3.0-only (the denial case).
static std::string make_transitive_gate_project(
    const std::string& buried_license = "GPL-3.0-only") {
    std::string root = make_tmpdir();
    nlohmann::json manifest;
    manifest["name"] = "myapp";
    manifest["licensePolicy"] = {{"deny", nlohmann::json::array({"GPL-*"})}};
    nlohmann::json target;
    target["type"] = "app";
    target["src"] = nlohmann::json::array({"x.cpp"});
    manifest["targets"]["t"] = target;
    manifest["deps"]["mid"] = "^1.0";
    write_file(root + "/vcpm.json", manifest.dump());

    nlohmann::json lock;
    lock["lockfileVersion"] = 1;
    lock["dependencies"]["mid"] = "8.1.1";
    write_file(root + "/vcpm.lock", lock.dump());

    // The installed tree: mid's own SPDX document (MIT).
    fs::create_directories(
        root + "/.dependencies/installed/x64-linux/include");
    nlohmann::json mid_pkg;
    mid_pkg["name"] = "mid";
    mid_pkg["licenseConcluded"] = "MIT";
    nlohmann::json mid_spdx;
    mid_spdx["packages"] = nlohmann::json::array({mid_pkg});
    write_file(root + "/.dependencies/installed/x64-linux/share/mid/"
                    "vcpkg.spdx.json",
               mid_spdx.dump());

    // THE GRAPH CACHE: the vcpkg channel's resolved closure. mid -> gpl.
    nlohmann::json graph;
    graph["graphVersion"] = 1;
    nlohmann::json mid_node;
    mid_node["version"] = "8.1.1";
    mid_node["license"] = "MIT";
    mid_node["deps"] = nlohmann::json::array({"gpl"});
    nlohmann::json gpl_node;
    gpl_node["version"] = "3.0";
    gpl_node["license"] = buried_license;
    gpl_node["deps"] = nlohmann::json::array();
    graph["packages"]["mid"] = mid_node;
    graph["packages"]["gpl"] = gpl_node;
    write_file(root + "/.dependencies/vcpm-graph.json", graph.dump());

    return root;
}

// R12.1 — THE BURIED-VIOLATION LAW: a GPL dep one edge down (named only by
// the graph cache) fails the gate, and the death names the FULL chain.
static void test_gate_transitive_chain() {
    std::string root = make_transitive_gate_project();
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' sbom --check-licenses");
    CHECK_MSG(r.code != 0,
              "a buried GPL dep must fail the gate, got: " + r.out);
    CHECK_MSG(contains(r.out, "myapp -> mid -> gpl"),
              "the death must name the full transitive chain, got: " + r.out);
    CHECK_MSG(contains(r.out, "GPL-3.0-only"),
              "the death must name the buried dep's license, got: " + r.out);
    fs::remove_all(root);
}

// R12.2 — THE CLEAN TRANSITIVE LAW: a transitive dep with a clean license
// passes the gate — the walk does not false-positive on what it finds.
static void test_gate_transitive_clean() {
    std::string root = make_transitive_gate_project("MIT");
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' sbom --check-licenses");
    CHECK_MSG(r.code == 0,
              "a clean transitive dep must pass the gate, got: " + r.out);
    fs::remove_all(root);
}

// R12.3 — THE DEEP CHAIN LAW: a violation three edges down names the FULL
// three-edge chain — the BFS naming scales past the first transitive edge.
static void test_gate_transitive_deep_chain() {
    std::string root = make_tmpdir();
    nlohmann::json manifest;
    manifest["name"] = "myapp";
    manifest["licensePolicy"] = {{"deny", nlohmann::json::array({"GPL-*"})}};
    nlohmann::json target;
    target["type"] = "app";
    target["src"] = nlohmann::json::array({"x.cpp"});
    manifest["targets"]["t"] = target;
    manifest["deps"]["mid"] = "^1.0";
    write_file(root + "/vcpm.json", manifest.dump());

    nlohmann::json lock;
    lock["lockfileVersion"] = 1;
    lock["dependencies"]["mid"] = "8.1.1";
    write_file(root + "/vcpm.lock", lock.dump());

    fs::create_directories(
        root + "/.dependencies/installed/x64-linux/include");
    nlohmann::json mid_pkg;
    mid_pkg["name"] = "mid";
    mid_pkg["licenseConcluded"] = "MIT";
    nlohmann::json mid_spdx;
    mid_spdx["packages"] = nlohmann::json::array({mid_pkg});
    write_file(root + "/.dependencies/installed/x64-linux/share/mid/"
                    "vcpkg.spdx.json",
               mid_spdx.dump());

    // THE GRAPH CACHE: mid -> sub -> gpl (three edges down).
    nlohmann::json graph;
    graph["graphVersion"] = 1;
    nlohmann::json mid_node;
    mid_node["version"] = "8.1.1";
    mid_node["license"] = "MIT";
    mid_node["deps"] = nlohmann::json::array({"sub"});
    nlohmann::json sub_node;
    sub_node["version"] = "1.0";
    sub_node["license"] = "MIT";
    sub_node["deps"] = nlohmann::json::array({"gpl"});
    nlohmann::json gpl_node;
    gpl_node["version"] = "3.0";
    gpl_node["license"] = "GPL-3.0-only";
    gpl_node["deps"] = nlohmann::json::array();
    graph["packages"]["mid"] = mid_node;
    graph["packages"]["sub"] = sub_node;
    graph["packages"]["gpl"] = gpl_node;
    write_file(root + "/.dependencies/vcpm-graph.json", graph.dump());

    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' sbom --check-licenses");
    CHECK_MSG(r.code != 0,
              "a deep buried GPL dep must fail the gate, got: " + r.out);
    CHECK_MSG(contains(r.out, "myapp -> mid -> sub -> gpl"),
              "the death must name the full deep chain, got: " + r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R13 — THE FULL-CLOSURE SBOM: `vcpm sbom --full-closure` emits the
// transitive closure (the bean-counters' full graph); the default SBOM stays
// top-level. The closure rides the SAME graph cache the gate walks — one
// resolution, two consumers.
// ---------------------------------------------------------------------------

static void test_sbom_full_closure() {
    std::string root = make_transitive_gate_project(); // mid -> gpl (cache)
    auto full = run("cd '" + root + "' && '" + g_vcpm +
                 "' sbom --full-closure");
    CHECK_MSG(full.code == 0, "--full-closure must emit, got: " + full.out);
    CHECK_MSG(contains(full.out, "gpl"),
              "the closure must include the buried dep, got: " + full.out);
    auto top = run("cd '" + root + "' && '" + g_vcpm + "' sbom");
    CHECK_MSG(top.code == 0, "the default SBOM must emit, got: " + top.out);
    CHECK_MSG(!contains(top.out, "gpl"),
              "the default SBOM must stay top-level, got: " + top.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R8 — THE `vcpm add` MUTATOR: declare a dep in vcpm.json with the
// licensePolicy pre-check BEFORE any byte lands, rewriting the manifest
// deterministically (every original byte preserved; ONE contiguous insertion
// carries the new member).
// ---------------------------------------------------------------------------
// The mutator writes the manifest, NOTHING else. THE LOCK IS INSTALL'S
// JURISDICTION: the lock records what RESOLVED (a version probed from vcpkg's
// status file, a rev from git rev-parse); `add` DECLARES — an unresolved
// version is a fabrication the honor law forbids. The laws pinned here, each
// a claim:
//
//   1. THE COMMAND LAW — `vcpm add <name>[@<spec>]` is a recognized verb;
//      --git <url> [--tag <t> | --rev <r>] and --path <dir> name the source;
//      an unknown flag dies.
//   2. THE ZERO-MUTATION LAW — a licensePolicy-blocked add dies nonzero and
//      vcpm.json is BYTE-IDENTICAL: the pre-check runs before any write.
//   3. THE FORMATTING LAW — the rewrite preserves every original byte; the
//      new member is ONE contiguous insertion (compact stays compact, pretty
//      keeps its indent, the dep appends after the last member).
//   4. THE SOURCE LAW — @spec is the vcpkg channel; --git/--path produce the
//      source objects the schema already speaks; tag+rev are contradictory
//      pins; a version spec cannot combine with a source.
//   5. THE PRE-CHECK LAW — the policy evaluates the new dep's evidence (the
//      installed port / the native package / honest NOASSERTION) before the
//      write, with the SAME matcher and failure modes as the gate.
//   6. THE ALREADY-DECLARED LAW — adding a declared dep dies by name.
//
// Magic numbers are evidence: every literal below is a claim.

// A hermetic ADD project: the manifest text AS-IS (the mutation tests assert
// exact bytes — the fixture never reformats), plus an optional installed
// vcpkg port (the pre-check's evidence for the vcpkg channel).
static std::string make_add_project(const std::string& manifest_text,
                                    const std::string& port_name = "",
                                    const std::string& port_license = "") {
    std::string root = make_tmpdir();
    write_file(root + "/vcpm.json", manifest_text);
    if (!port_name.empty()) {
        fs::create_directories(
            root + "/.dependencies/installed/x64-linux/include");
        nlohmann::json pkg;
        pkg["name"] = port_name;
        pkg["licenseConcluded"] = port_license;
        nlohmann::json spdx;
        spdx["packages"] = nlohmann::json::array();
        spdx["packages"].push_back(pkg);
        write_file(root + "/.dependencies/installed/x64-linux/share/" +
                       port_name + "/vcpkg.spdx.json",
                   spdx.dump());
    }
    return root;
}

static std::string read_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The in-process re-validation oracle: the mutated text must parse + validate
// (the semantic half of the mutation assertions).
static bool manifest_parses(const std::string& text,
                            vcpm::manifest::model& out) {
    auto vr = vcpm::manifest::validate(text, "vcpm.json");
    if (!vr.ok) return false;
    out = vr.manifest;
    return true;
}

// ---------------------------------------------------------------------------
// R8.1 — THE ZERO-MUTATION LAW: a denied add dies nonzero and the manifest is
// byte-identical — the pre-check ran BEFORE any byte landed.
// ---------------------------------------------------------------------------

static void test_add_denied_zero_mutation() {
    const std::string orig =
        R"JSON({"name":"myapp","licensePolicy":{"deny":["GPL-*"]},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig, "gpldep", "GPL-3.0-only");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add gpldep");
    CHECK_MSG(r.code != 0, "a denied add must die nonzero, got: " + r.out);
    CHECK_MSG(contains(r.out, "gpldep"),
              "the death must name the offending dep");
    CHECK_MSG(contains(r.out, "GPL-3.0-only"),
              "the death must name the license");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a blocked add must leave vcpm.json byte-identical");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.2 — THE FORMATTING LAW (compact): the new member is ONE contiguous
// insertion — every original byte survives; the dep appends after the last.
// ---------------------------------------------------------------------------

static void test_add_vcpkg_clean() {
    const std::string orig =
        R"JSON({"name":"myapp","version":"1.0.0","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"zlib":"^1.2.11"}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","version":"1.0.0","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"zlib":"^1.2.11","fmt":"^11.0.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^11.0.0");
    CHECK_MSG(r.code == 0, "vcpm add fmt@^11.0.0 must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    CHECK_MSG(contains(r.out, "fmt"), "the success must name the dep");
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the rewrite must be the original bytes + ONE insertion "
              "(got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    if (m.deps.count("fmt"))
        CHECK_EQ(m.deps["fmt"].spec, std::string("^11.0.0"));
    else
        CHECK_MSG(false, "the mutated manifest must carry fmt");
    if (m.deps.count("zlib"))
        CHECK_EQ(m.deps["zlib"].spec, std::string("^1.2.11"));
    else
        CHECK_MSG(false, "the mutated manifest must keep zlib");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.3 — THE FORMATTING LAW (pretty): the insertion keeps the file's indent
// and colon style — a pretty manifest stays pretty, byte for byte.
// ---------------------------------------------------------------------------

static void test_add_pretty_preserves_formatting() {
    const std::string orig = R"JSON({
  "name": "myapp",
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "aaa": "^1.0"
  }
})JSON";
    const std::string expected = R"JSON({
  "name": "myapp",
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "aaa": "^1.0",
    "fmt": "^2.0"
  }
})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^2.0");
    CHECK_MSG(r.code == 0, "vcpm add fmt@^2.0 must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the pretty rewrite must keep every original byte + the "
              "indented insertion (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    if (m.deps.count("fmt"))
        CHECK_EQ(m.deps["fmt"].spec, std::string("^2.0"));
    else
        CHECK_MSG(false, "the mutated manifest must carry fmt");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.4 — a manifest WITHOUT a deps field grows one (appended after the last
// top-level member — key order preserved, the new field LAST).
// ---------------------------------------------------------------------------

static void test_add_creates_deps_field() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"fmt":"^1.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^1.0");
    CHECK_MSG(r.code == 0, "vcpm add fmt@^1.0 must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the new deps field must be appended (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    CHECK_EQ(m.name, std::string("myapp"));
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.5 — an EMPTY deps object receives the member in place.
// ---------------------------------------------------------------------------

static void test_add_into_empty_deps() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"fmt":"^1.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^1.0");
    CHECK_MSG(r.code == 0, "vcpm add fmt@^1.0 must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the empty deps object must receive the member (got: " +
                  after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    if (m.deps.count("fmt"))
        CHECK_EQ(m.deps["fmt"].spec, std::string("^1.0"));
    else
        CHECK_MSG(false, "the mutated manifest must carry fmt");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.6 — THE SOURCE LAW (git): --git + --tag produce the source object the
// schema already speaks; the pin rides as a TAG (movable, defers to the lock).
// ---------------------------------------------------------------------------

static void test_add_git() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add clip --git https://github.com/dacap/clip.git "
                 "--tag v1.9");
    CHECK_MSG(r.code == 0, "vcpm add clip --git ... --tag v1.9 must exit 0, "
                           "got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    CHECK_MSG(contains(r.out, "clip"), "the success must name the dep");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("clip")) {
        const auto& d = m.deps["clip"];
        CHECK_EQ(d.source_kind, std::string("git"));
        CHECK_EQ(d.source_git, std::string("https://github.com/dacap/clip.git"));
        CHECK_EQ(d.source_pin, std::string("v1.9"));
        CHECK_MSG(d.source_pin_is_tag,
                  "a --tag pin must ride as a tag (the V13-R2 hierarchy)");
    } else {
        CHECK_MSG(false, "the mutated manifest must carry clip");
    }
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.7 — THE SOURCE LAW (git + rev): a --rev pin is immutable commit intent
// (source_pin_is_tag false — the V13-R2 hierarchy's other half).
// ---------------------------------------------------------------------------

static void test_add_git_rev() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add clip --git https://example.com/clip.git "
                 "--rev deadbeef123");
    CHECK_MSG(r.code == 0, "vcpm add clip --git ... --rev ... must exit 0, "
                           "got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("clip")) {
        CHECK_EQ(m.deps["clip"].source_pin, std::string("deadbeef123"));
        CHECK_MSG(!m.deps["clip"].source_pin_is_tag,
                  "a --rev pin must ride as a rev (immutable intent)");
    } else {
        CHECK_MSG(false, "the mutated manifest must carry clip");
    }
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.8 — THE SOURCE LAW (path): --path produces {"path": ...}.
// ---------------------------------------------------------------------------

static void test_add_path() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --path ../mylib");
    CHECK_MSG(r.code == 0, "vcpm add mylib --path ../mylib must exit 0, "
                           "got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("mylib")) {
        CHECK_EQ(m.deps["mylib"].source_kind, std::string("path"));
        CHECK_EQ(m.deps["mylib"].source_path, std::string("../mylib"));
    } else {
        CHECK_MSG(false, "the mutated manifest must carry mylib");
    }
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.9 — THE ALREADY-DECLARED LAW: adding a declared dep dies by name.
// ---------------------------------------------------------------------------

static void test_add_already_declared() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"fmt":"^11.0.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^12.0.0");
    CHECK_MSG(r.code != 0, "re-adding a declared dep must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "already"),
              "the death must say the dep is already declared");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a rejected add must leave vcpm.json untouched");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.10 — THE SOURCE LAW (adjudication): the CLI enforces the schema's own
// combination laws BEFORE writing: tag-without-git, spec-with-source,
// git+path, tag+rev all die.
// ---------------------------------------------------------------------------

static void test_add_flag_conflicts() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    const std::string pre = "cd '" + root + "' && '" + g_vcpm + "' add ";

    auto a = run(pre + "fmt --tag v1");
    CHECK_MSG(a.code != 0, "--tag without --git must die, got: " + a.out);
    CHECK_MSG(contains(a.out, "--tag"),
              "the death must name the offending flag");

    auto b = run(pre + "fmt@^1.0 --git https://example.com/x.git");
    CHECK_MSG(b.code != 0,
              "a version spec cannot combine with --git, got: " + b.out);

    auto c = run(pre + "fmt --git https://example.com/x.git --path ../x");
    CHECK_MSG(c.code != 0, "--git + --path name ONE source, got: " + c.out);

    auto d = run(pre +
                 "fmt --git https://example.com/x.git --tag t --rev r");
    CHECK_MSG(d.code != 0, "tag+rev are contradictory pins, got: " + d.out);

    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a rejected add must leave vcpm.json untouched");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.11 — THE PRE-CHECK LAW (strict): allowUnknown:false + NO evidence (no
// installed port) = an unknown license — the add dies BEFORE writing.
// ---------------------------------------------------------------------------

static void test_add_unknown_strict() {
    const std::string orig =
        R"JSON({"name":"myapp","licensePolicy":{"allowUnknown":false},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^1.0");
    CHECK_MSG(r.code != 0,
              "allowUnknown:false must forbid an unknown-license add, got: " +
                  r.out);
    CHECK_MSG(contains(r.out, "fmt"),
              "the death must name the unknown dep");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a blocked add must leave vcpm.json byte-identical");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.12 — THE PRE-CHECK LAW (lenient): a policy that says NOTHING about
// unknown licenses (allowUnknown absent) does not forbid them — the add
// passes and lands.
// ---------------------------------------------------------------------------

static void test_add_unknown_lenient() {
    const std::string orig =
        R"JSON({"name":"myapp","licensePolicy":{"deny":["GPL-*"]},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add fmt@^1.0");
    CHECK_MSG(r.code == 0,
              "allowUnknown absent must NOT forbid an unknown-license add, "
              "got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("fmt"))
        CHECK_EQ(m.deps["fmt"].spec, std::string("^1.0"));
    else
        CHECK_MSG(false, "the mutated manifest must carry fmt");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.13 — THE PRE-CHECK LAW (native channel): a --path dep's evidence is the
// package's OWN vcpm.json license — a GPL sibling under a deny policy dies
// with zero mutation.
// ---------------------------------------------------------------------------

static void test_add_path_dep_precheck() {
    std::string root = make_tmpdir();
    const std::string proj_manifest =
        R"JSON({"name":"myapp","licensePolicy":{"deny":["GPL-*"]},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    write_file(root + "/proj/vcpm.json", proj_manifest);
    write_file(root + "/mylib/vcpm.json",
               R"JSON({"name":"mylib","license":"GPL-3.0-only"})JSON");
    auto r = run("cd '" + root + "/proj' && '" + g_vcpm +
                 "' add mylib --path ../mylib");
    CHECK_MSG(r.code != 0,
              "a GPL path dep under a deny policy must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "GPL-3.0-only"),
              "the death must name the license the package states");
    CHECK_MSG(read_text(root + "/proj/vcpm.json") == proj_manifest,
              "a blocked add must leave vcpm.json byte-identical");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R8.14 — the manifest path rides as the second positional (the default
// vcpm.json spelled out — the disambiguation: the FIRST positional is
// ALWAYS the dep spec; `add` has no script-name ambiguity to arbitrate).
// ---------------------------------------------------------------------------

static void test_add_explicit_manifest() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add fmt@^1.0 vcpm.json");
    CHECK_MSG(r.code == 0,
              "vcpm add fmt@^1.0 vcpm.json must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("fmt"))
        CHECK_EQ(m.deps["fmt"].spec, std::string("^1.0"));
    else
        CHECK_MSG(false, "the mutated manifest must carry fmt");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R9 — THE `vcpm remove` MUTATOR: the twin of `add`. Remove a declared
// dependency from vcpm.json SURGICALLY: the member's byte range — its comma
// and the whitespace that would dangle — excised, every OTHER byte preserved.
// ---------------------------------------------------------------------------
// THE EXCISION LAW, pinned by exact bytes:
//   - the LAST member: the comma BEFORE it rides out (the previous value's
//     end connects to whatever follows);
//   - the FIRST member (of two or more): the comma AFTER it + the whitespace
//     up to the next member's key ride out (the object's opening whitespace
//     connects to the next member);
//   - the ONLY member: the object's entire inner span rides out — `{}`.
// THE SELF-CHECK: the mutated text must re-parse, re-validate, AND no longer
// carry the dep — or nothing is written. Removing an UNDECLARED dep dies by
// name, zero mutation. THE LOCK IS INSTALL'S JURISDICTION (a stale pin dies
// at the next install, which regenerates the lock from the manifest — add's
// twin law).
//
// Magic numbers are evidence: every literal below is a claim.

// ---------------------------------------------------------------------------
// R9.1 — the LAST member (compact): the comma before it rides out; every
// other byte survives.
// ---------------------------------------------------------------------------

static void test_remove_last_compact() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0","fmt":"^2.0"}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove fmt");
    CHECK_MSG(r.code == 0, "vcpm remove fmt must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the excision must keep every other byte (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    CHECK_MSG(!m.deps.count("fmt"), "the removed dep must be gone");
    CHECK_MSG(m.deps.count("aaa") == 1, "the other dep must survive");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.2 — the FIRST member (pretty): the comma after it + the whitespace up
// to the next key ride out; the pretty indent survives.
// ---------------------------------------------------------------------------

static void test_remove_first_pretty() {
    const std::string orig = R"JSON({
  "name": "myapp",
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "aaa": "^1.0",
    "fmt": "^2.0"
  }
})JSON";
    const std::string expected = R"JSON({
  "name": "myapp",
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "fmt": "^2.0"
  }
})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove aaa");
    CHECK_MSG(r.code == 0, "vcpm remove aaa must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the excision must keep every other byte (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    CHECK_MSG(!m.deps.count("aaa"), "the removed dep must be gone");
    CHECK_MSG(m.deps.count("fmt") == 1, "the other dep must survive");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.3 — the MIDDLE member (compact): both commas adjudicate — the one
// before it rides out with the member.
// ---------------------------------------------------------------------------

static void test_remove_middle_compact() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0","fmt":"^2.0","zzz":"^3.0"}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0","zzz":"^3.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove fmt");
    CHECK_MSG(r.code == 0, "vcpm remove fmt must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the excision must keep every other byte (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    CHECK_MSG(!m.deps.count("fmt"), "the removed dep must be gone");
    CHECK_MSG(m.deps.count("aaa") == 1 && m.deps.count("zzz") == 1,
              "the other deps must survive");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.4 — the ONLY member (compact): the object's entire inner span rides out
// — `"deps":{}` (an empty deps object is legal).
// ---------------------------------------------------------------------------

static void test_remove_only_compact() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0"}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove aaa");
    CHECK_MSG(r.code == 0, "vcpm remove aaa must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the lone member's slot rides out entirely (got: " + after +
                  ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    CHECK_MSG(m.deps.empty(), "the deps object must be empty");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.5 — the ONLY member (pretty): the excision law is style-independent —
// the inner span rides out, `{}`.
// ---------------------------------------------------------------------------

static void test_remove_only_pretty() {
    const std::string orig = R"JSON({
  "name": "myapp",
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "aaa": "^1.0"
  }
})JSON";
    const std::string expected = R"JSON({
  "name": "myapp",
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {}
})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove aaa");
    CHECK_MSG(r.code == 0, "vcpm remove aaa must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the lone member's slot rides out entirely (got: " + after +
                  ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.6 — the UNDECLARED law: removing a dep that is not declared dies by
// name, with ZERO disk mutation.
// ---------------------------------------------------------------------------

static void test_remove_undeclared() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove fmt");
    CHECK_MSG(r.code != 0, "removing an undeclared dep must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "fmt"), "the death must name the dep");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a rejected removal must leave vcpm.json untouched");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.7 — the manifest path rides as the second positional (add's twin law).
// ---------------------------------------------------------------------------

static void test_remove_explicit_manifest() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"aaa":"^1.0","fmt":"^2.0"}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' remove fmt vcpm.json");
    CHECK_MSG(r.code == 0, "vcpm remove fmt vcpm.json must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    CHECK_MSG(!m.deps.count("fmt") && m.deps.count("aaa") == 1,
              "fmt must be gone and aaa must survive");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R9.8 — no name: the verb dies with its own usage.
// ---------------------------------------------------------------------------

static void test_remove_no_name() {
    std::string root = make_add_project(
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' remove");
    CHECK_MSG(r.code != 0, "vcpm remove with no name must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "requires"),
              "the death must say what is missing");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R10 — THE `--registry`/`--package` SOURCE FLAGS: the V13 declared-
// registry channel joins the mutator. The wire shape EXISTS
// ({"registry": ..., "package": ...}), so this is pure mutator extension.
// ---------------------------------------------------------------------------
// THE FLAG LAWS: --package requires --registry (the schema's own words);
// --registry requires --package at the CLI (a registry source names what to
// fetch); the ONE-source law extends (registry+git/path die); a version spec
// cannot combine with a registry source (the spec belongs to the vcpkg
// channel). THE PRE-CHECK: a registry dep has NO installed evidence at add
// time — honest NOASSERTION (the lenient policy passes, the strict one dies).
//
// Magic numbers are evidence: every literal below is a claim.

// ---------------------------------------------------------------------------
// R10.1 — the clean registry add (compact): the registry source object rides
// in the file's own style.
// ---------------------------------------------------------------------------

static void test_add_registry_clean() {
    const std::string orig =
        R"JSON({"name":"myapp","registries":{"myreg":{"kind":"vcpm-git","url":"https://example.com/myreg.git"}},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","registries":{"myreg":{"kind":"vcpm-git","url":"https://example.com/myreg.git"}},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"mylib":{"registry":"myreg","package":"mylib"}}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg --package mylib");
    CHECK_MSG(r.code == 0,
              "vcpm add mylib --registry ... --package ... must exit 0, got: " +
                  r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the registry source object must ride (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    if (m.deps.count("mylib")) {
        const auto& d = m.deps["mylib"];
        CHECK_EQ(d.source_kind, std::string("registry"));
        CHECK_EQ(d.source_registry, std::string("myreg"));
        CHECK_EQ(d.source_package, std::string("mylib"));
    } else {
        CHECK_MSG(false, "the mutated manifest must carry mylib");
    }
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.2 — the registry add (pretty): the member rides the object's pretty
// style (the value object carries the file's colon spacing).
// ---------------------------------------------------------------------------

static void test_add_registry_pretty() {
    const std::string orig = R"JSON({
  "name": "myapp",
  "registries": {
    "myreg": {
      "kind": "vcpm-git",
      "url": "https://example.com/myreg.git"
    }
  },
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "aaa": "^1.0"
  }
})JSON";
    const std::string expected = R"JSON({
  "name": "myapp",
  "registries": {
    "myreg": {
      "kind": "vcpm-git",
      "url": "https://example.com/myreg.git"
    }
  },
  "targets": {
    "t": {
      "type": "app",
      "src": [
        "x.cpp"
      ]
    }
  },
  "deps": {
    "aaa": "^1.0",
    "mylib": {"registry": "myreg", "package": "mylib"}
  }
})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg --package mylib");
    CHECK_MSG(r.code == 0, "vcpm add mylib --registry ... must exit 0, got: " +
                               r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the pretty registry member must ride (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    if (m.deps.count("mylib"))
        CHECK_EQ(m.deps["mylib"].source_kind, std::string("registry"));
    else
        CHECK_MSG(false, "the mutated manifest must carry mylib");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.3 — THE PACKAGE-REQUIRES-REGISTRY LAW: --package without --registry
// dies (the schema's own words, at the CLI).
// ---------------------------------------------------------------------------

static void test_add_package_without_registry() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --package mylib");
    CHECK_MSG(r.code != 0, "--package without --registry must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "--package"),
              "the death must name the offending flag");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a rejected add must leave vcpm.json untouched");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.4 — THE REGISTRY-REQUIRES-PACKAGE LAW: --registry without --package
// dies at the CLI (a registry source names what to fetch).
// ---------------------------------------------------------------------------

static void test_add_registry_without_package() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg");
    CHECK_MSG(r.code != 0, "--registry without --package must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "--registry"),
              "the death must name the offending flag");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.5 — THE ONE-SOURCE LAW extends: registry + git die.
// ---------------------------------------------------------------------------

static void test_add_registry_git_conflict() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg --package mylib "
                 "--git https://example.com/x.git");
    CHECK_MSG(r.code != 0,
              "--registry + --git name ONE source, got: " + r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.6 — a version spec cannot combine with a registry source (the spec
// belongs to the vcpkg channel).
// ---------------------------------------------------------------------------

static void test_add_registry_spec_conflict() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib@^1.0 --registry myreg --package mylib");
    CHECK_MSG(r.code != 0,
              "a version spec cannot combine with --registry, got: " + r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.7 — THE PRE-CHECK LAW (strict): a registry dep has NO installed
// evidence at add time — allowUnknown:false dies on the honest NOASSERTION.
// ---------------------------------------------------------------------------

static void test_add_registry_unknown_strict() {
    const std::string orig =
        R"JSON({"name":"myapp","registries":{"myreg":{"kind":"vcpm-git","url":"https://example.com/myreg.git"}},"licensePolicy":{"allowUnknown":false},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg --package mylib");
    CHECK_MSG(r.code != 0,
              "allowUnknown:false must forbid a no-evidence registry add, "
              "got: " + r.out);
    CHECK_MSG(contains(r.out, "mylib"),
              "the death must name the dep");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a blocked add must leave vcpm.json byte-identical");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.8 — THE PRE-CHECK LAW (lenient): a policy that says NOTHING about
// unknown licenses passes the no-evidence registry add, and the dep lands.
// ---------------------------------------------------------------------------

static void test_add_registry_unknown_lenient() {
    const std::string orig =
        R"JSON({"name":"myapp","registries":{"myreg":{"kind":"vcpm-git","url":"https://example.com/myreg.git"}},"licensePolicy":{"deny":["GPL-*"]},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg --package mylib");
    CHECK_MSG(r.code == 0,
              "allowUnknown absent must NOT forbid a no-evidence registry "
              "add, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("mylib"))
        CHECK_EQ(m.deps["mylib"].source_registry, std::string("myreg"));
    else
        CHECK_MSG(false, "the mutated manifest must carry mylib");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R10.9 — THE DECLARED-REGISTRY LAW (V13's root-level law, at the CLI): a
// dep references the registry table, it does not fabricate it — an
// undeclared registry dies BEFORE any mutation with a clear message (not as
// the self-check's internal error).
// ---------------------------------------------------------------------------

static void test_add_registry_undeclared() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add mylib --registry myreg --package mylib");
    CHECK_MSG(r.code != 0,
              "an undeclared registry must die, got: " + r.out);
    CHECK_MSG(contains(r.out, "not declared"),
              "the death must say the registry is not declared");
    CHECK_MSG(contains(r.out, "myreg"),
              "the death must name the registry");
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a blocked add must leave vcpm.json byte-identical");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// V23-R11 — THE SCOPE MEMBER: the Commander's ruling (stone tablet, 2026-12-16)
// — a dep carries an open-vocabulary `scope` (dev/ci/qa/staging/whatever), and
// the licensePolicy exempts WHICH scopes it likes. Not npm's binary
// devDependencies — a spectrum, Mew-cartridge minimal but extensible.
// ---------------------------------------------------------------------------
// THE REASONING (the Commander's own): some teams DO use copyleft tools
// locally but never ship them — a GPL test framework in the `dev` scope must
// not fail the production copyleft gate. THE LAWS:
//
//   1. THE SCOPE MEMBER LAW — the dep value object carries an OPTIONAL
//      "scope" (a non-empty string; the open vocabulary). Unscoped = the
//      empty default = production = GATED (the safe default).
//   2. THE SPEC MEMBER LAW — the dep value object carries an OPTIONAL "spec"
//      (the vcpkg version spec in object clothing — a scoped vcpkg dep keeps
//      its version). "spec" + a source kind is a contradiction (the spec
//      belongs to the vcpkg channel).
//   3. THE EXEMPTION LAW — the licensePolicy exempts scopes: "ignoreDevDeps"
//      (bool) exempts the "dev" scope; "ignoreScopes" (array of scope names)
//      exempts each named scope. An UNscoped dep is NEVER exempt.
//   4. THE PRE-CHECK LAW — `vcpm add` honors the exemption: a dev-scoped GPL
//      add passes under ignoreDevDeps (the tool is used locally, never
//      shipped); an UNscoped GPL add still dies.
//   5. THE CLI LAW — `vcpm add --scope <name>` names the scope; `--dev` IS
//      `--scope dev`; the two together die (ONE scope).
//   6. THE SBOM LAW — the component carries the scope (CycloneDX "scope").
//
// Magic numbers are evidence: every literal below is a claim.

// ---------------------------------------------------------------------------
// R11.1 — THE SCOPE + SPEC MEMBER LAWS (the schema, in-process).
// ---------------------------------------------------------------------------

static void test_scope_schema() {
    // The scoped vcpkg dep: the object form carries spec + scope.
    auto vr = vcpm::manifest::validate(
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"gtest":{"spec":"^1.0","scope":"dev"}}})JSON",
        "vcpm.json");
    CHECK_MSG(vr.ok, "scoped vcpkg dep must validate: " + diag(vr));
    if (vr.ok) {
        CHECK_EQ(vr.manifest.deps["gtest"].scope, std::string("dev"));
        CHECK_EQ(vr.manifest.deps["gtest"].spec, std::string("^1.0"));
    }
    // The bare scoped dep: scope alone, no spec.
    auto vr2 = vcpm::manifest::validate(
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"gtest":{"scope":"dev"}}})JSON",
        "vcpm.json");
    CHECK_MSG(vr2.ok, "bare scoped dep must validate: " + diag(vr2));
    if (vr2.ok) {
        CHECK_EQ(vr2.manifest.deps["gtest"].scope, std::string("dev"));
        CHECK_MSG(vr2.manifest.deps["gtest"].spec.empty(),
                  "bare scoped dep has no spec");
    }
    // The scoped source dep: scope rides with the source.
    auto vr3 = vcpm::manifest::validate(
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"tool":{"git":"https://example.com/t.git","scope":"ci"}}})JSON",
        "vcpm.json");
    CHECK_MSG(vr3.ok, "scoped git dep must validate: " + diag(vr3));
    if (vr3.ok) {
        CHECK_EQ(vr3.manifest.deps["tool"].scope, std::string("ci"));
        CHECK_EQ(vr3.manifest.deps["tool"].source_kind, std::string("git"));
    }
}

// ---------------------------------------------------------------------------
// R11.2 — THE SCHEMA DEATHS: an empty scope is a silent no-op (it dies);
// "spec" + a source kind is a contradiction (it dies).
// ---------------------------------------------------------------------------

static void test_scope_deaths() {
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"g":{"scope":""}}})JSON",
                  "scope"),
              "an empty scope must die naming the field");
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"g":{"spec":"^1.0","git":"https://example.com/x.git"}}})JSON",
                  "spec"),
              "spec + a source kind must die naming the field");
}

// ---------------------------------------------------------------------------
// R11.3 — THE ignoreScopes MEMBER LAW: the policy's flexible exemption list.
// ---------------------------------------------------------------------------

static void test_ignore_scopes_schema() {
    auto vr = vcpm::manifest::validate(
        R"JSON({"name":"myapp","licensePolicy":{"deny":["GPL-*"],"ignoreScopes":["ci","qa"]},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
        "vcpm.json");
    CHECK_MSG(vr.ok, "ignoreScopes must validate: " + diag(vr));
    if (vr.ok) {
        CHECK_EQ(vr.manifest.license_policy.ignoreScopes.size(), size_t(2));
        CHECK_EQ(vr.manifest.license_policy.ignoreScopes[0],
                 std::string("ci"));
    }
    // An empty scope element is a silent no-op — it dies.
    CHECK_MSG(dies_naming_field(
                  R"JSON({"name":"myapp","licensePolicy":{"ignoreScopes":[""]},"targets":{"t":{"type":"app","src":["x.cpp"]}}})JSON",
                  "licensePolicy"),
              "an empty ignoreScopes element must die");
}

// A hermetic scoped-gate project: a manifest carrying policy_json as its
// licensePolicy and ONE dep in the object form {"spec": "^1.0", "scope":
// scope}, a lock pinning it, and an installed port whose vcpkg.spdx.json
// concludes license.
static std::string make_scope_gate_project(const std::string& policy_json,
                                           const std::string& dep_name,
                                           const std::string& scope,
                                           const std::string& license) {
    std::string root = make_tmpdir();
    nlohmann::json manifest;
    manifest["name"] = "myapp";
    manifest["licensePolicy"] = nlohmann::json::parse(policy_json);
    nlohmann::json target;
    target["type"] = "app";
    target["src"] = nlohmann::json::array();
    target["src"].push_back("x.cpp");
    manifest["targets"]["t"] = target;
    nlohmann::json dep;
    dep["spec"] = "^1.0";
    dep["scope"] = scope;
    manifest["deps"][dep_name] = dep;
    write_file(root + "/vcpm.json", manifest.dump());

    nlohmann::json lock;
    lock["lockfileVersion"] = 1;
    lock["dependencies"][dep_name] = "1.0";
    write_file(root + "/vcpm.lock", lock.dump());

    fs::create_directories(root + "/.dependencies/installed/x64-linux/include");
    nlohmann::json pkg;
    pkg["name"] = dep_name;
    pkg["licenseConcluded"] = license;
    nlohmann::json spdx;
    spdx["packages"] = nlohmann::json::array();
    spdx["packages"].push_back(pkg);
    write_file(root + "/.dependencies/installed/x64-linux/share/" + dep_name +
                   "/vcpkg.spdx.json",
               spdx.dump());
    return root;
}

// ---------------------------------------------------------------------------
// R11.4 — THE EXEMPTION LAW (dev): ignoreDevDeps exempts the dev-scoped GPL
// dep — the copyleft tool used locally, never shipped.
// ---------------------------------------------------------------------------

static void test_gate_scope_exempt_dev() {
    std::string root = make_scope_gate_project(
        R"JSON({"deny":["GPL-*"],"ignoreDevDeps":true})JSON", "gpltest",
        "dev", "GPL-3.0-only");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code == 0,
              "a dev-scoped GPL dep must be exempt under ignoreDevDeps, got: " +
                  r.out);
    CHECK_MSG(contains(r.out, "exempt"),
              "the clean pass must report the exemption");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.5 — THE EXEMPTION LAW (ci): ignoreScopes exempts the named scope.
// ---------------------------------------------------------------------------

static void test_gate_scope_exempt_ci() {
    std::string root = make_scope_gate_project(
        R"JSON({"deny":["GPL-*"],"ignoreScopes":["ci","qa"]})JSON", "gpltool",
        "ci", "GPL-3.0-only");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code == 0,
              "a ci-scoped GPL dep must be exempt via ignoreScopes, got: " +
                  r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.6 — THE SAFE DEFAULT: a dev-scoped dep WITHOUT ignoreDevDeps is still
// gated (the exemption is opt-in, never automatic).
// ---------------------------------------------------------------------------

static void test_gate_scope_not_exempt_without_flag() {
    std::string root = make_scope_gate_project(R"JSON({"deny":["GPL-*"]})JSON",
                                               "gpltest", "dev",
                                               "GPL-3.0-only");
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' sbom --check-licenses");
    CHECK_MSG(r.code != 0,
              "a dev-scoped GPL dep must still die WITHOUT ignoreDevDeps, "
              "got: " + r.out);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.7 — THE CLI LAW (--dev): `vcpm add gtest@^1.0 --dev` writes the object
// form {"spec": "^1.0", "scope": "dev"} — the scoped vcpkg dep keeps its
// version.
// ---------------------------------------------------------------------------

static void test_add_scope_dev() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"gtest":{"spec":"^1.0","scope":"dev"}}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add gtest@^1.0 --dev");
    CHECK_MSG(r.code == 0, "vcpm add gtest@^1.0 --dev must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the scoped dep must ride in the object form (got: " + after +
                  ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    if (m.deps.count("gtest"))
        CHECK_EQ(m.deps["gtest"].scope, std::string("dev"));
    else
        CHECK_MSG(false, "the mutated manifest must carry gtest");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.8 — THE CLI LAW (--scope, bare): `vcpm add tool --scope ci` writes
// {"scope": "ci"} — the bare scoped dep (no spec).
// ---------------------------------------------------------------------------

static void test_add_scope_ci_bare() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    const std::string expected =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{"tool":{"scope":"ci"}}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm + "' add tool --scope ci");
    CHECK_MSG(r.code == 0, "vcpm add tool --scope ci must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    const std::string after = read_text(root + "/vcpm.json");
    CHECK_MSG(after == expected,
              "the bare scoped dep must ride (got: " + after + ")");
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(after, m),
              "the mutated manifest must re-validate");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.9 — THE CLI LAW (collision): --dev and --scope name ONE scope — the
// two together die.
// ---------------------------------------------------------------------------

static void test_add_scope_conflict() {
    const std::string orig =
        R"JSON({"name":"myapp","targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig);
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add tool --dev --scope ci");
    CHECK_MSG(r.code != 0, "--dev and --scope name ONE scope, got: " + r.out);
    CHECK_MSG(read_text(root + "/vcpm.json") == orig,
              "a rejected add must leave vcpm.json untouched");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.10 — THE PRE-CHECK LAW: a dev-scoped GPL add PASSES under
// ignoreDevDeps (the exemption reaches the pre-check); the dep lands scoped.
// ---------------------------------------------------------------------------

static void test_add_scope_precheck_exempt() {
    const std::string orig =
        R"JSON({"name":"myapp","licensePolicy":{"deny":["GPL-*"],"ignoreDevDeps":true},"targets":{"t":{"type":"app","src":["x.cpp"]}},"deps":{}})JSON";
    std::string root = make_add_project(orig, "gpltest", "GPL-3.0-only");
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' add gpltest@^1.0 --dev");
    CHECK_MSG(r.code == 0,
              "a dev-scoped GPL add must pass under ignoreDevDeps, got: " +
                  r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    vcpm::manifest::model m;
    CHECK_MSG(manifest_parses(read_text(root + "/vcpm.json"), m),
              "the mutated manifest must re-validate");
    if (m.deps.count("gpltest"))
        CHECK_EQ(m.deps["gpltest"].scope, std::string("dev"));
    else
        CHECK_MSG(false, "the mutated manifest must carry gpltest");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// R11.11 — THE SBOM LAW: the component carries the scope (CycloneDX "scope").
// ---------------------------------------------------------------------------

static void test_sbom_scope_tagging() {
    std::string root =
        make_scope_gate_project(R"JSON({})JSON", "gtest", "dev", "MIT");
    auto r = run("cd '" + root + "' && '" + g_vcpm +
                 "' sbom --format cyclonedx");
    CHECK_MSG(r.code == 0, "vcpm sbom must exit 0, got: " + r.out);
    if (r.code != 0) { fs::remove_all(root); return; }
    nlohmann::json v;
    if (!sbom_json(r.out, "sbom(cdx)", v)) { fs::remove_all(root); return; }
    bool found = false;
    if (v.contains("components") && v["components"].is_array()) {
        for (const auto& c : v["components"]) {
            if (!c.is_object() || c.value("name", std::string("")) != "gtest")
                continue;
            found = true;
            CHECK_EQ(c.value("scope", std::string("")), std::string("dev"));
        }
    }
    CHECK_MSG(found, "components must include the scoped dep gtest");
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom, test_v22_exports.cpp).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_license_schema();
    test_license_policy_schema();
    test_cli_validate();
    test_sbom_cli_cyclonedx();
    test_sbom_cli_determinism();
    test_sbom_cli_spdx();
    test_sbom_cli_out();
    test_sbom_cli_default_format();
    test_sbom_cli_honor();
    test_sbom_cli_path_dep();
    test_sbom_cli_bad_format();
    test_sbom_check_licenses_denied();
    test_sbom_check_licenses_clean();
    test_sbom_check_licenses_unknown_strict();
    test_sbom_check_licenses_unknown_lenient();
    test_gate_transitive_chain();
    test_gate_transitive_clean();
    test_gate_transitive_deep_chain();
    test_sbom_full_closure();
    test_add_denied_zero_mutation();
    test_add_vcpkg_clean();
    test_add_pretty_preserves_formatting();
    test_add_creates_deps_field();
    test_add_into_empty_deps();
    test_add_git();
    test_add_git_rev();
    test_add_path();
    test_add_already_declared();
    test_add_flag_conflicts();
    test_add_unknown_strict();
    test_add_unknown_lenient();
    test_add_path_dep_precheck();
    test_add_explicit_manifest();
    test_remove_last_compact();
    test_remove_first_pretty();
    test_remove_middle_compact();
    test_remove_only_compact();
    test_remove_only_pretty();
    test_remove_undeclared();
    test_remove_explicit_manifest();
    test_remove_no_name();
    test_add_registry_clean();
    test_add_registry_pretty();
    test_add_package_without_registry();
    test_add_registry_without_package();
    test_add_registry_git_conflict();
    test_add_registry_spec_conflict();
    test_add_registry_unknown_strict();
    test_add_registry_unknown_lenient();
    test_add_registry_undeclared();
    test_scope_schema();
    test_scope_deaths();
    test_ignore_scopes_schema();
    test_gate_scope_exempt_dev();
    test_gate_scope_exempt_ci();
    test_gate_scope_not_exempt_without_flag();
    test_add_scope_dev();
    test_add_scope_ci_bare();
    test_add_scope_conflict();
    test_add_scope_precheck_exempt();
    test_sbom_scope_tagging();
    return harness::summary("test_v23_sbom_and_add");
}