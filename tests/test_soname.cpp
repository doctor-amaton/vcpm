// tests/test_soname.cpp — V2.1: the versioned shared library (the keystone).
//
// The laws pinned here:
//
//   1. SEMANTICS IN, FLAGS OUT — the manifest declares MEANING
//      ("sharedVersion": "1.2.3", "soname": "5"); the emitter translates
//      meaning into -Wl,-soname + symlinks. Raw flags never ride the
//      manifest (the sacred law).
//   2. THE DISTRO LAW — no distro accepts an unversioned .so. A declared
//      sharedVersion emits the REAL lib<name>.so.X.Y.Z, sets the SONAME
//      lib<name>.so.N (N = the soname override, else the major), and lays
//      the lib<name>.so.N + lib<name>.so symlinks.
//   3. THE CHAIN IS RELOCATABLE — every symlink carries a RELATIVE target
//      (basename), so the whole bin/ tree moves without breaking.
//   4. STAGING CARRIES SYMLINKS BYTE-FOR-BYTE — the staged link's target
//      string equals the build tree's; the receipt proves it (uninstall's
//      hash verification follows the link, exactly as staging hashed it).
//   5. BACKCOMPAT — an undeclared sharedVersion leaves the historic .so law
//      untouched: no soname flag, no symlink edges, same bytes.
//   6. THE JURISDICTION — sharedVersion/soname steer a shared lib's SONAME;
//      app/test/custom targets die at parse (the exports precedent); a
//      static lib keeps the field inert (the exports precedent).
//
// E2E tests compile and RUN real binaries with the real ninja + real
// readelf. Magic numbers are evidence; every literal below is a claim the
// implementation must honor.

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                  // per-run fixture dir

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
    char tmpl[] = "/tmp/vcpm-soname-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// The versioned fixture: a shared lib with sharedVersion 1.2.3, consumed by
// an app. The lib's public header proves publicIncludeDirs still rides.
static const char* k_manifest_versioned = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/add.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "shared",
      "sharedVersion": "1.2.3"
    },
    "demo": {
      "type": "app",
      "src": ["app/main.cpp"],
      "deps": ["mathlib"]
    }
  },
  "scripts": { "start": "./.build/bin/demo" }
})JSON";

// The soname override: same lib, ABI number pinned to 5 (the version says
// 1.2.3 — the ABI says 5; the override wins).
static const char* k_manifest_soname_override = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/add.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "shared",
      "sharedVersion": "1.2.3",
      "soname": "5"
    },
    "demo": {
      "type": "app",
      "src": ["app/main.cpp"],
      "deps": ["mathlib"]
    }
  }
})JSON";

// The unversioned twin: the historic law, pinned against drift.
static const char* k_manifest_unversioned = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/add.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "shared"
    },
    "demo": {
      "type": "app",
      "src": ["app/main.cpp"],
      "deps": ["mathlib"]
    }
  }
})JSON";

// The static twin: sharedVersion on a STATIC lib is inert (the exports
// precedent — the field belongs to the target definition, the emitter only
// honors it where a solink edge exists).
static const char* k_manifest_static_versioned = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/add.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "static",
      "sharedVersion": "1.2.3"
    },
    "demo": {
      "type": "app",
      "src": ["app/main.cpp"],
      "deps": ["mathlib"]
    }
  }
})JSON";

// The staging fixture: versioned lib + app, install block.
static const char* k_manifest_install = R"JSON({
  "name": "fixture",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/add.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "shared",
      "sharedVersion": "1.2.3"
    },
    "demo": {
      "type": "app",
      "src": ["app/main.cpp"],
      "deps": ["mathlib"]
    }
  },
  "install": { "targets": ["demo", "mathlib"] }
})JSON";

static const char* k_add_hpp = "#pragma once\nint add(int, int);\n";
static const char* k_add_cpp =
    "#include \"add.hpp\"\nint add(int a, int b) { return a + b; }\n";
static const char* k_main_cpp =
    "#include \"add.hpp\"\n"
    "#include <cstdio>\n"
    "int main() { std::printf(\"demo: add(2,3)=%d\\n\", add(2, 3)); return 0; }\n";

// Writes the fixture tree under root; returns the manifest path.
static std::string make_fixture(const std::string& root,
                                const std::string& manifest_text) {
    write_file(root + "/src/mathlib/add.hpp", k_add_hpp);
    write_file(root + "/src/mathlib/add.cpp", k_add_cpp);
    write_file(root + "/app/main.cpp", k_main_cpp);
    write_file(root + "/vcpm.json", manifest_text);
    return root + "/vcpm.json";
}

static vcpm::ninja::toolchain gcc_toolchain() {
    return vcpm::ninja::toolchain{"gcc", "gcc", "g++", "ar"};
}

static vcpm::ninja::result emit_fixture(const std::string& manifest_text,
                                        const std::string& fixture_root) {
    auto vr = vcpm::manifest::validate(manifest_text, "vcpm.json");
    if (!vr.ok) return {false, "", {"manifest did not validate"}};
    return vcpm::ninja::emit(vr.manifest, gcc_toolchain(),
                             fs::path(fixture_root));
}

// ---------------------------------------------------------------------------
// 1. Schema — the sharedVersion/soname domain and the jurisdiction
// ---------------------------------------------------------------------------

static void test_schema_shared_version_domain() {
    // The valid shape carries through to the model.
    auto ok = vcpm::manifest::validate(k_manifest_versioned, "vcpm.json");
    CHECK_MSG(ok.ok, "sharedVersion 1.2.3 must validate, got: " +
                         [ok] {
                             std::string s;
                             for (auto& e : ok.errors) s += e.message + "; ";
                             return s;
                         }());
    if (ok.ok) {
        for (const auto& t : ok.manifest.targets)
            if (t.name == "mathlib")
                CHECK_EQ(t.shared_version, std::string("1.2.3"));
    }
    // The domain: exactly three dot-separated non-negative integer
    // components. Everything else dies at parse.
    for (const char* bad :
         {"1.2", "1.2.3.4", "a.b.c", "1..3", "", "1.2.x", "1.2.3-", ".1.2.3"}) {
        auto m = nlohmann::json::parse(k_manifest_versioned);
        m["targets"]["mathlib"]["sharedVersion"] = bad;
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, std::string("sharedVersion \"") + bad +
                              "\" must be rejected");
    }
    // A non-string dies naming the field (the diagnostic names the member).
    {
        auto m = nlohmann::json::parse(k_manifest_versioned);
        m["targets"]["mathlib"]["sharedVersion"] = 42;
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, "a numeric sharedVersion must be rejected");
        bool named = false;
        for (const auto& e : vr.errors)
            if (e.message.find("sharedVersion") != std::string::npos)
                named = true;
        CHECK_MSG(named, "the diagnostic must name \"sharedVersion\"");
    }
}

static void test_schema_soname_domain() {
    // The override shape: soname + sharedVersion together validate.
    auto ok = vcpm::manifest::validate(k_manifest_soname_override,
                                       "vcpm.json");
    CHECK_MSG(ok.ok, "soname 5 with sharedVersion must validate, got: " +
                         [ok] {
                             std::string s;
                             for (auto& e : ok.errors) s += e.message + "; ";
                             return s;
                         }());
    if (ok.ok) {
        for (const auto& t : ok.manifest.targets)
            if (t.name == "mathlib")
                CHECK_EQ(t.soname, std::string("5"));
    }
    // The domain: the ABI number — digits only, non-empty.
    for (const char* bad : {"abc", "1.2", "", "so.5", "-1", " 5"}) {
        auto m = nlohmann::json::parse(k_manifest_soname_override);
        m["targets"]["mathlib"]["soname"] = bad;
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, std::string("soname \"") + bad +
                              "\" must be rejected");
    }
    // The orphan law: a soname without sharedVersion names nothing — it
    // dies at parse, not in the emitter.
    {
        auto m = nlohmann::json::parse(k_manifest_soname_override);
        m["targets"]["mathlib"].erase("sharedVersion");
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, "an orphan soname (no sharedVersion) must be rejected");
    }
}

static void test_schema_version_fields_jurisdiction() {
    // app/test/custom have no SONAME to steer: the member dies at parse
    // (the exports jurisdiction law).
    {
        auto m = nlohmann::json::parse(k_manifest_versioned);
        m["targets"]["demo"]["sharedVersion"] = "1.2.3";
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, "sharedVersion on an app must be rejected");
    }
    {
        auto m = nlohmann::json::parse(k_manifest_versioned);
        m["targets"]["demo"]["soname"] = "1";
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, "soname on an app must be rejected");
    }
    {
        auto m = nlohmann::json::parse(k_manifest_versioned);
        m["targets"]["customish"] = {{"type", "custom"},
                                     {"cmd", "echo hi"},
                                     {"inputs", nlohmann::json::array()},
                                     {"outputs", nlohmann::json::array({"o.txt"})},
                                     {"sharedVersion", "1.2.3"}};
        auto vr = vcpm::manifest::validate(m.dump(2), "vcpm.json");
        CHECK_MSG(!vr.ok, "sharedVersion on a custom target must be rejected");
    }
    // The static lib keeps the field INERT (the exports precedent): it
    // validates, and the emitter simply never reaches a solink edge.
    auto inert = vcpm::manifest::validate(k_manifest_static_versioned,
                                          "vcpm.json");
    CHECK_MSG(inert.ok, "sharedVersion on a static lib must validate (inert)");
}

// ---------------------------------------------------------------------------
// 2. The emitter — pure string claims (no compiler invocation)
// ---------------------------------------------------------------------------

static void test_emit_versioned_naming() {
    std::string root = g_tmp + "/emit-versioned";
    make_fixture(root, k_manifest_versioned);
    auto r = emit_fixture(k_manifest_versioned, root);
    CHECK(r.ok);
    // The REAL file carries the full version.
    CHECK_MSG(r.text.find("build .build/bin/libmathlib.so.1.2.3: solink") !=
                  std::string::npos,
              "the versioned real file must be the solink output");
    // The SONAME rides the edge as a flag (semantics translated, never
    // declared): N = the major of 1.2.3.
    CHECK_MSG(r.text.find("-Wl,-soname,libmathlib.so.1") != std::string::npos,
              "the solink edge must carry -Wl,-soname,libmathlib.so.1");
    // The symlink rule: relative targets (relocatable), per-edge linkrel.
    CHECK_MSG(r.text.find("rule symlink") != std::string::npos,
              "the symlink rule must exist");
    CHECK_MSG(r.text.find("ln -sfn $linkrel $out") != std::string::npos,
              "the symlink rule must lay a RELATIVE link");
    // The chain: .so.1 -> the real file; .so -> .so.1.
    CHECK_MSG(r.text.find(
                  "build .build/bin/libmathlib.so.1: symlink "
                  ".build/bin/libmathlib.so.1.2.3") != std::string::npos,
              "libmathlib.so.1 must symlink the real file");
    CHECK_MSG(r.text.find("linkrel = libmathlib.so.1.2.3") !=
                  std::string::npos,
              "the .so.1 link must carry the basename target");
    CHECK_MSG(r.text.find("build .build/bin/libmathlib.so: symlink "
                          ".build/bin/libmathlib.so.1") !=
                  std::string::npos,
              "libmathlib.so must symlink libmathlib.so.1");
    CHECK_MSG(r.text.find("linkrel = libmathlib.so.1") != std::string::npos,
              "the .so link must carry the basename target");
}

static void test_emit_soname_override() {
    std::string root = g_tmp + "/emit-override";
    make_fixture(root, k_manifest_soname_override);
    auto r = emit_fixture(k_manifest_soname_override, root);
    CHECK(r.ok);
    // The version still names the real file; the override steers the SONAME.
    CHECK_MSG(r.text.find("build .build/bin/libmathlib.so.1.2.3: solink") !=
                  std::string::npos,
              "the real file keeps the full version");
    CHECK_MSG(r.text.find("-Wl,-soname,libmathlib.so.5") != std::string::npos,
              "the soname override must win over the derived major");
    CHECK_MSG(r.text.find(
                  "build .build/bin/libmathlib.so.5: symlink "
                  ".build/bin/libmathlib.so.1.2.3") != std::string::npos,
              "the override soname must symlink the real file");
    CHECK_MSG(r.text.find("build .build/bin/libmathlib.so: symlink "
                          ".build/bin/libmathlib.so.5") !=
                  std::string::npos,
              "the dev symlink must follow the override");
    CHECK_MSG(r.text.find("-Wl,-soname,libmathlib.so.1") == std::string::npos,
              "the derived major must NOT ride when overridden");
}

static void test_emit_unversioned_unchanged() {
    // Backcompat: no sharedVersion -> the historic law, byte for byte.
    std::string root = g_tmp + "/emit-unversioned";
    make_fixture(root, k_manifest_unversioned);
    auto r = emit_fixture(k_manifest_unversioned, root);
    CHECK(r.ok);
    CHECK_MSG(r.text.find("build .build/bin/libmathlib.so: solink") !=
                  std::string::npos,
              "the unversioned .so law must stand");
    CHECK_MSG(r.text.find("-Wl,-soname") == std::string::npos,
              "an unversioned lib must carry NO soname flag");
    CHECK_MSG(r.text.find("rule symlink") == std::string::npos,
              "an unversioned lib must lay NO symlink edges");
    CHECK_MSG(r.text.find("linkrel") == std::string::npos,
              "no linkrel may ride an unversioned plan");
}

static void test_emit_static_versioned_inert() {
    // A static archive has no solink edge: the version field rides inert.
    std::string root = g_tmp + "/emit-static";
    make_fixture(root, k_manifest_static_versioned);
    auto r = emit_fixture(k_manifest_static_versioned, root);
    CHECK(r.ok);
    CHECK_MSG(r.text.find("build .build/bin/libmathlib.a: ar") !=
                  std::string::npos,
              "the static archive must keep its ar edge");
    CHECK_MSG(r.text.find("-Wl,-soname") == std::string::npos,
              "a static lib must carry NO soname flag");
    CHECK_MSG(r.text.find("rule symlink") == std::string::npos,
              "a static lib must lay NO symlink edges");
}

static void test_emit_versioned_deterministic() {
    // The determinism law rides the new channel: same input -> same bytes.
    std::string root = g_tmp + "/emit-det";
    make_fixture(root, k_manifest_versioned);
    auto a = emit_fixture(k_manifest_versioned, root);
    auto b = emit_fixture(k_manifest_versioned, root);
    CHECK(a.ok);
    CHECK(b.ok);
    CHECK_MSG(a.text == b.text,
              "the emitter must be deterministic with versioned libs too");
}

// ---------------------------------------------------------------------------
// 3. End-to-end — real build, real loader, real readelf, real staging
// ---------------------------------------------------------------------------

static void test_e2e_versioned_build_and_run() {
    std::string root = g_tmp + "/e2e-versioned";
    make_fixture(root, k_manifest_versioned);
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "versioned build must succeed: " + r.out);

    // The real file carries the full version.
    CHECK_MSG(fs::exists(root + "/.build/bin/libmathlib.so.1.2.3"),
              "the versioned real file must exist");
    CHECK_MSG(!fs::is_symlink(root + "/.build/bin/libmathlib.so.1.2.3"),
              "the real file must be a regular file");

    // The chain: .so.1 -> the real file; .so -> .so.1. RELATIVE targets
    // (the relocatability law) — pinned by the exact string.
    std::error_code ec;
    CHECK_MSG(fs::is_symlink(root + "/.build/bin/libmathlib.so.1", ec),
              "libmathlib.so.1 must be a symlink");
    CHECK_EQ(fs::read_symlink(root + "/.build/bin/libmathlib.so.1", ec).string(),
             std::string("libmathlib.so.1.2.3"));
    CHECK_MSG(fs::is_symlink(root + "/.build/bin/libmathlib.so", ec),
              "libmathlib.so must be a symlink");
    CHECK_EQ(fs::read_symlink(root + "/.build/bin/libmathlib.so", ec).string(),
             std::string("libmathlib.so.1"));

#if defined(__APPLE__)
    // The Mach-O ground truth: otool -D reads the install_name (the ABI
    // identity baked into the real file); otool -l reads the consumer's
    // recorded dep (LC_LOAD_DYLIB).
    auto dyn = run("otool -D " + root + "/.build/bin/libmathlib.so.1.2.3");
    CHECK_MSG(dyn.code == 0, "otool -D must exit 0: " + dyn.out);
    CHECK_MSG(dyn.out.find("@rpath/libmathlib.so.1") != std::string::npos,
              "the real file must carry install_name @rpath/libmathlib.so.1, "
              "got: " +
                  dyn.out);

    // The consumer records the install_name and RUNS without env hacks:
    // rpath @loader_path finds libmathlib.so.1 in the build tree.
    auto demo_dyn = run("otool -l " + root + "/.build/bin/demo");
    CHECK_MSG(demo_dyn.out.find("@rpath/libmathlib.so.1") !=
                  std::string::npos,
              "the app must record @rpath/libmathlib.so.1 (the install_name), "
              "got: " +
                  demo_dyn.out);
#else
    // The SONAME is baked into the real file (readelf is the ground truth).
    auto dyn = run("readelf -d " + root + "/.build/bin/libmathlib.so.1.2.3");
    CHECK_MSG(dyn.code == 0, "readelf must exit 0: " + dyn.out);
    CHECK_MSG(dyn.out.find("SONAME") != std::string::npos &&
                  dyn.out.find("libmathlib.so.1") != std::string::npos,
              "the real file must carry SONAME libmathlib.so.1, got: " +
                  dyn.out);

    // The consumer links against the SONAME (NEEDED, bare — the loader's
    // contract), and RUNS without LD_LIBRARY_PATH: rpath $ORIGIN finds
    // libmathlib.so.1 in the build tree.
    auto demo_dyn = run("readelf -d " + root + "/.build/bin/demo");
    CHECK_MSG(demo_dyn.out.find("libmathlib.so.1") != std::string::npos,
              "the app must NEED libmathlib.so.1 (the SONAME), got: " +
                  demo_dyn.out);
#endif
    auto demo = run(root + "/.build/bin/demo");
    CHECK_MSG(demo.code == 0, "the app must run via rpath, got: " + demo.out);
    CHECK_MSG(demo.out.find("demo: add(2,3)=5") != std::string::npos,
              "the app must produce the lib's answer, got: " + demo.out);
}

static void test_e2e_staging_carries_symlinks() {
    std::string root = g_tmp + "/e2e-stage";
    make_fixture(root, k_manifest_install);
    const std::string pfx = root + "/pfx";
    auto r = run("cd " + root + " && " + g_vcpm + " install --prefix " + pfx);
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);

    // The real file stages at lib/ with its full version.
    CHECK_MSG(fs::exists(pfx + "/lib/libmathlib.so.1.2.3"),
              "the staged real file must exist");
    CHECK_MSG(!fs::is_symlink(pfx + "/lib/libmathlib.so.1.2.3"),
              "the staged real file must be a regular file");

    // THE BYTE-FOR-BYTE LAW: the staged links carry the SAME relative
    // targets as the build tree — the chain resolves inside lib/.
    std::error_code ec;
    CHECK_MSG(fs::is_symlink(pfx + "/lib/libmathlib.so.1", ec),
              "the staged libmathlib.so.1 must be a symlink");
    CHECK_EQ(fs::read_symlink(pfx + "/lib/libmathlib.so.1", ec).string(),
             std::string("libmathlib.so.1.2.3"));
    CHECK_MSG(fs::is_symlink(pfx + "/lib/libmathlib.so", ec),
              "the staged libmathlib.so must be a symlink");
    CHECK_EQ(fs::read_symlink(pfx + "/lib/libmathlib.so", ec).string(),
             std::string("libmathlib.so.1"));

    // The receipt proves every staged artifact (the uninstall contract).
    std::ifstream rin(pfx + "/share/fixture/.vcpm-receipt.json");
    auto receipt = nlohmann::json::parse(rin, nullptr, false);
    CHECK(receipt.is_object());
    if (receipt.is_object() && receipt.contains("files")) {
        for (const char* rel :
             {"lib/libmathlib.so.1.2.3", "lib/libmathlib.so.1",
              "lib/libmathlib.so", "bin/demo"})
            CHECK_MSG(receipt["files"].contains(rel),
                      std::string("the receipt must list ") + rel);
    }

    // The staged app RUNS: rpath $ORIGIN/../lib resolves the SONAME chain.
    auto demo = run(pfx + "/bin/demo");
    CHECK_MSG(demo.code == 0, "the staged app must run via rpath, got: " +
                                  demo.out);
    CHECK_MSG(demo.out.find("demo: add(2,3)=5") != std::string::npos,
              "the staged app must produce the lib's answer, got: " +
                  demo.out);
}

static void test_e2e_uninstall_removes_symlinks() {
    std::string root = g_tmp + "/e2e-uninstall";
    make_fixture(root, k_manifest_install);
    const std::string pfx = root + "/pfx";
    auto r = run("cd " + root + " && " + g_vcpm + " install --prefix " + pfx);
    CHECK_MSG(r.code == 0, "install must succeed: " + r.out);

    auto un = run(g_vcpm + " uninstall --prefix " + pfx + " " +
                  root + "/vcpm.json");
    CHECK_MSG(un.code == 0, "uninstall must succeed: " + un.out);

    // The symlinks are GONE (fs::remove unlinks the link, never the
    // target — and the hash verification followed the chain, exactly as
    // staging hashed it).
    std::error_code ec;
    CHECK_MSG(!fs::exists(pfx + "/lib/libmathlib.so.1.2.3", ec),
              "the staged real file must be removed");
    CHECK_MSG(!fs::is_symlink(pfx + "/lib/libmathlib.so.1", ec),
              "the staged libmathlib.so.1 symlink must be removed");
    CHECK_MSG(!fs::is_symlink(pfx + "/lib/libmathlib.so", ec),
              "the staged libmathlib.so symlink must be removed");
    CHECK_MSG(!fs::exists(pfx + "/share/fixture/.vcpm-receipt.json", ec),
              "a complete uninstall removes the receipt");
}

// ---------------------------------------------------------------------------
// 4. THE SONAME ABI CHECK (V2.2): after a build, a STALE ABI link — a
// consumer whose NEEDED SONAME disagrees with the library's CURRENT SONAME —
// warns by name. A consistent build is silent. The check rides the build
// (it is a diagnosis on top of the product, never fatal) and skips itself
// when no versioned lib exists (the common case stays fast).
// ---------------------------------------------------------------------------

static void test_abi_check_silent_on_consistent_build() {
    std::string root = g_tmp + "/abi-ok";
    make_fixture(root, k_manifest_versioned);
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "build must succeed: " + r.out);
    CHECK_MSG(r.out.find("ABI mismatch") == std::string::npos,
              "a consistent build must be ABI-silent: " + r.out);
}

static void test_abi_check_catches_stale_link() {
    std::string root = g_tmp + "/abi-stale";
    make_fixture(root, k_manifest_versioned);
    auto r = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r.code == 0, "first build must succeed: " + r.out);
    // Overwrite the real file with a v2 library (ABI identity libmathlib.so.2).
#if defined(__APPLE__)
    const std::string id_flag = "-Wl,-install_name,@rpath/libmathlib.so.2";
#else
    const std::string id_flag = "-Wl,-soname,libmathlib.so.2";
#endif
    auto swap = run("cd " + root + " && g++ -shared -fPIC " + id_flag +
                    " -o .build/bin/libmathlib.so.1.2.3 src/mathlib/add.cpp");
    CHECK_MSG(swap.code == 0, "the v2 library must compile: " + swap.out);
    // THE MTIME LAW (learned the honest way): the link rule births a
    // -Wl,-t depfile that lists the .so as a REGULAR dep of the consumer,
    // so a .so newer than the consumer binary would relink it — restoring
    // consistency and hiding the stale link. Backdate the real file to
    // add.o's mtime: it then sits BETWEEN add.o and the consumer binary,
    // every edge stays clean, ninja is a no-op, and the consumer keeps its
    // stale NEEDED (libmathlib.so.1) while the library carries .so.2. A
    // real stale-ABI tree the check must find.
    auto backdate = run("cd " + root +
                        " && touch -r .build/obj/mathlib/src/mathlib/add.o"
                        " .build/bin/libmathlib.so.1.2.3");
    CHECK_MSG(backdate.code == 0, "the backdate must succeed: " + backdate.out);
    // Re-run the build: ninja has no work, but the ABI check scans the tree
    // and finds the stale link.
    auto r2 = run("cd " + root + " && " + g_vcpm + " build");
    CHECK_MSG(r2.code == 0, "the second build must succeed: " + r2.out);
    CHECK_MSG(r2.out.find("ABI mismatch") != std::string::npos,
              "the ABI check must warn on the stale link: " + r2.out);
    CHECK_MSG(r2.out.find("libmathlib.so.1") != std::string::npos &&
                  r2.out.find("libmathlib.so.2") != std::string::npos,
              "the warning must name BOTH ABI versions: " + r2.out);
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // E2E tests cd into fixture dirs; a relative binary path would die
        // there. Canonicalize once, here, so every run() sees an absolute
        // path (house idiom).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_soname");

    // 1. schema
    test_schema_shared_version_domain();
    test_schema_soname_domain();
    test_schema_version_fields_jurisdiction();

    // 2. emitter (pure)
    test_emit_versioned_naming();
    test_emit_soname_override();
    test_emit_unversioned_unchanged();
    test_emit_static_versioned_inert();
    test_emit_versioned_deterministic();

    // 3. end-to-end
    test_e2e_versioned_build_and_run();
    test_e2e_staging_carries_symlinks();
    test_e2e_uninstall_removes_symlinks();

    // 4. the SONAME ABI check
    test_abi_check_silent_on_consistent_build();
    test_abi_check_catches_stale_link();

    return harness::summary("test_soname");
}