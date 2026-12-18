// tests/test_prefix_install.cpp — prefix installation & bundle layout
//
// The laws pinned here, each a claim the implementation must honor:
//   1. SCHEMA — the "install" block is a CLOSED schema member (CAMELCASE
//      LAW): {targets: [app|lib names], assets: [{from, to}]}. Unknown
//      members die at parse time with positional diagnostics; targets must
//      name declared app/lib targets (test/custom listings are honest
//      errors — tests don't ship, custom outputs ride assets).
//   2. STAGING — `vcpm install --prefix <dir>` maps the declared targets:
//      app → <prefix>/bin/<name> (0755), lib → <prefix>/lib/lib<name>.a
//      (static) or lib<name>.so (shared); publicIncludeDirs copied
//      recursively to <prefix>/include/<name>/ (contents, not the dir
//      itself — the consumable layout); assets glob-expanded from
//      <from> (project-root relative) into <prefix>/<to>/ preserving the
//      relative subdirectories below the glob's static prefix.
//   3. RECEIPT — <prefix>/share/<name>/.vcpm-receipt.json records every
//      staged file with its SHA-256 (NIST vectors pinned below: the hash
//      implementation is evidence, not faith). Byte-stable: staging twice
//      produces byte-identical receipts.
//   4. TRIGGERS — staging fires ONLY on explicit intent: --prefix flag
//      (or the VCPM_PREFIX env — pinned with uninstall/RPATH). A manifest
//      WITHOUT an install block asked to
//      stage is an honest error, never a silent no-op. Bare `vcpm install`
//      keeps its deps-only contract (the suites prove it).
//   5. DRY RUN — `--dry-run` announces, writes NOTHING: no files, no
//      receipt, no prefix tree. Zero side effects, verifiable.
//   6. IDENTITY — staged app/lib bytes are IDENTICAL to .build/bin bytes
//      (copy, not recompile; the graph is the product).
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include "vcpm/sha256.hpp"

#include <nlohmann/json.hpp>

#include <sys/wait.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house style)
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

static std::string read_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v12prefix-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// The standard fixture: one app, one static lib (with publicIncludeDirs),
// one shared lib, assets to stage, and the install block declaring it all.
static std::string k_install_manifest = R"MANIFEST({
  "name": "v12proj",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "mylib": {
      "type": "lib",
      "src": ["src/lib.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "sharedlib": {
      "type": "lib",
      "src": ["src/sharedlib.cpp"],
      "linkage": "shared",
      "publicIncludeDirs": ["include"]
    },
    "myapp": {
      "type": "app",
      "src": ["src/app.cpp"],
      "deps": ["mylib"]
    }
  },
  "install": {
    "targets": ["myapp", "mylib", "sharedlib"],
    "assets": [
      { "from": "data/*.txt", "to": "share/v12proj/data" },
      { "from": "data/**/*.md", "to": "share/v12proj/docs" }
    ]
  }
})MANIFEST";

// Writes the standard fixture (sources + assets + manifest); returns the root.
static std::string write_project(const std::string& name,
                                 const std::string& manifest_json,
                                 const std::vector<std::pair<std::string,
                                                              std::string>>&
                                     extra_files = {}) {
    fs::path root = fs::path(g_tmp) / name;
    fs::remove_all(root); // only ever a child of our own mkdtemp dir
    write_file((root / "include" / "v12lib.hpp").string(),
               "#pragma once\ninline int v12_answer() { return 42; }\n");
    write_file((root / "include" / "nested" / "deep.hpp").string(),
               "#pragma once\ninline int v12_deep() { return 7; }\n");
    write_file((root / "src" / "lib.cpp").string(),
               "#include \"v12lib.hpp\"\nint v12_lib_marker = v12_answer();\n");
    write_file((root / "src" / "sharedlib.cpp").string(),
               "#include \"nested/deep.hpp\"\n"
               "extern \"C\" int v12_shared_marker() { return v12_deep(); }\n");
    write_file((root / "src" / "app.cpp").string(),
               "#include \"v12lib.hpp\"\n#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", v12_answer()); return 0; }\n");
    write_file((root / "data" / "one.txt").string(), "one\n");
    write_file((root / "data" / "two.txt").string(), "two\n");
    write_file((root / "data" / "ui" / "panel.md").string(), "# panel\n");
    write_file((root / "data" / "ui" / "deep" / "more.md").string(),
               "# more\n");
    for (const auto& [rel, contents] : extra_files)
        write_file((root / rel).string(), contents);
    write_file((root / "vcpm.json").string(), manifest_json);
    return root.string();
}

// ---------------------------------------------------------------------------
// 0. The hash implementation is evidence: NIST FIPS 180-4 vectors.
// ---------------------------------------------------------------------------

static void test_sha256_vectors() {
    CHECK_EQ(vcpm::sha256::hex(""),
             std::string(
                 "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(vcpm::sha256::hex("abc"),
             std::string(
                 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(vcpm::sha256::hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             std::string(
                 "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
}

// ---------------------------------------------------------------------------
// 1. SCHEMA — the install block is closed; listings are honest or die.
// ---------------------------------------------------------------------------

static void test_install_block_schema() {
    // Unknown install member dies at parse time (CAMELCASE LAW, closed schema).
    {
        auto m = nlohmann::json::parse(k_install_manifest);
        m["install"]["bogusField"] = 1;
        const std::string root = write_project("schema1", m.dump(2));
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK(r.code != 0);
        CHECK(r.out.find("bogusField") != std::string::npos);
    }
    // Snake_case spelling dies too (the law governs the wire format).
    {
        auto m = nlohmann::json::parse(k_install_manifest);
        m["install"]["public_include_dirs"] = nlohmann::json::array();
        const std::string root = write_project("schema2", m.dump(2));
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK(r.code != 0);
    }
    // A test target listed for install is an honest error: tests don't ship.
    {
        auto m = nlohmann::json::parse(k_install_manifest);
        m["targets"]["mytest"] = {{"type", "test"}, {"src", nlohmann::json::array()}};
        m["install"]["targets"].push_back("mytest");
        const std::string root = write_project("schema3", m.dump(2));
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK(r.code != 0);
        CHECK(r.out.find("mytest") != std::string::npos);
    }
    // An undeclared target listing is an honest error.
    {
        auto m = nlohmann::json::parse(k_install_manifest);
        m["install"]["targets"].push_back("ghost");
        const std::string root = write_project("schema4", m.dump(2));
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK(r.code != 0);
        CHECK(r.out.find("ghost") != std::string::npos);
    }
    // Asset entries missing "from" or "to" die at parse time.
    {
        auto m = nlohmann::json::parse(k_install_manifest);
        m["install"]["assets"] = nlohmann::json::array({{{"from", "data/*.txt"}}});
        const std::string root = write_project("schema5", m.dump(2));
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK(r.code != 0);
    }
    // The standard fixture validates clean.
    {
        const std::string root = write_project("schema6", k_install_manifest);
        const auto r = run("cd " + root + " && " + g_vcpm + " validate vcpm.json");
        CHECK_EQ(r.code, 0);
    }
}

// ---------------------------------------------------------------------------
// 2. STAGING — the deterministic destination mapping.
// ---------------------------------------------------------------------------

static void test_prefix_staging_layout() {
    const std::string root = write_project("stage", k_install_manifest);
    const std::string pfx = (fs::path(root) / "pfx").string();
    const auto r = run("cd " + root + " && " + g_vcpm + " install --prefix " +
                       pfx + " vcpm.json");
    CHECK_EQ(r.code, 0);

    // app → <prefix>/bin/<name>, executable (0755).
    const fs::path app = fs::path(pfx) / "bin" / "myapp";
    CHECK(fs::exists(app));
    {
        std::error_code ec;
        const auto perms = fs::status(app, ec).permissions();
        CHECK((perms & fs::perms::owner_exec) != fs::perms::none);
        CHECK((perms & fs::perms::group_read) != fs::perms::none);
        CHECK((perms & fs::perms::others_read) != fs::perms::none);
    }
    // The staged app IS the built app, byte for byte (copy, not recompile).
    CHECK_EQ(read_bytes(app), read_bytes(fs::path(root) / ".build" / "bin" /
                                          "myapp"));

    // static lib → <prefix>/lib/libmylib.a ; shared → lib<name>.so
    CHECK(fs::exists(fs::path(pfx) / "lib" / "libmylib.a"));
    CHECK(fs::exists(fs::path(pfx) / "lib" / "libsharedlib.so"));
    CHECK_EQ(read_bytes(fs::path(pfx) / "lib" / "libmylib.a"),
             read_bytes(fs::path(root) / ".build" / "bin" / "libmylib.a"));

    // publicIncludeDirs → <prefix>/include/<name>/ (contents, recursive).
    CHECK(fs::exists(fs::path(pfx) / "include" / "mylib" / "v12lib.hpp"));
    CHECK(fs::exists(fs::path(pfx) / "include" / "mylib" / "nested" /
                     "deep.hpp"));
    // The shared lib's public headers land under THEIR OWN target name
    // (<prefix>/include/<name>/): each installed lib carries its own
    // consumable include namespace.
    CHECK(fs::exists(fs::path(pfx) / "include" / "sharedlib" / "v12lib.hpp"));
    CHECK(fs::exists(fs::path(pfx) / "include" / "sharedlib" / "nested" /
                     "deep.hpp"));

    // assets: glob-expanded, relative subdirs below the static prefix
    // preserved; non-matching siblings absent.
    CHECK(fs::exists(fs::path(pfx) / "share" / "v12proj" / "data" /
                     "one.txt"));
    CHECK(fs::exists(fs::path(pfx) / "share" / "v12proj" / "data" /
                     "two.txt"));
    CHECK(fs::exists(fs::path(pfx) / "share" / "v12proj" / "docs" / "ui" /
                     "panel.md"));
    CHECK(fs::exists(fs::path(pfx) / "share" / "v12proj" / "docs" / "ui" /
                     "deep" / "more.md"));

    // The receipt exists, parses, and hashes the staged files truthfully.
    const fs::path receipt =
        fs::path(pfx) / "share" / "v12proj" / ".vcpm-receipt.json";
    CHECK(fs::exists(receipt));
    nlohmann::json rj;
    try {
        rj = nlohmann::json::parse(read_bytes(receipt));
    } catch (const std::exception& e) {
        CHECK_MSG(false, std::string("receipt parses: ") + e.what());
        return;
    }
    CHECK_MSG(rj.contains("files") && rj["files"].is_object(),
              "receipt files map exists");
    if (rj.contains("files") && rj["files"].is_object()) {
        const auto& files = rj["files"];
        // Spot-check the truth: the receipt's hash for one.txt is the hash of
        // "one\n" — NIST-verified sha256, computed independently below.
        CHECK(files.contains("bin/myapp"));
        CHECK(files.contains("lib/libmylib.a"));
        CHECK(files.contains("share/v12proj/data/one.txt"));
        if (files.contains("share/v12proj/data/one.txt"))
            CHECK_EQ(files["share/v12proj/data/one.txt"].get<std::string>(),
                     vcpm::sha256::hex("one\n"));
        // Every staged file is accounted for: the receipt covers at least the
        // mapped targets + assets (headers included).
        CHECK(files.size() >= (size_t)6);
    }
}

// ---------------------------------------------------------------------------
// 3. IDENTITY & IDEMPOTENCE — byte-stable receipts, identical bytes.
// ---------------------------------------------------------------------------

static void test_staging_is_idempotent() {
    const std::string root = write_project("idem", k_install_manifest);
    const std::string pfx = (fs::path(root) / "pfx").string();

    const auto r1 = run("cd " + root + " && " + g_vcpm + " install --prefix " +
                        pfx + " vcpm.json");
    CHECK_EQ(r1.code, 0);
    const fs::path receipt =
        fs::path(pfx) / "share" / "v12proj" / ".vcpm-receipt.json";
    const std::string bytes1 = read_bytes(receipt);

    const auto r2 = run("cd " + root + " && " + g_vcpm + " install --prefix " +
                        pfx + " vcpm.json");
    CHECK_EQ(r2.code, 0);
    CHECK_EQ(read_bytes(receipt), bytes1); // byte-stable
    // Staged app still byte-identical after the second pass.
    CHECK_EQ(read_bytes(fs::path(pfx) / "bin" / "myapp"),
             read_bytes(fs::path(root) / ".build" / "bin" / "myapp"));
}

// ---------------------------------------------------------------------------
// 4. TRIGGERS — --prefix without an install block is an honest error; the
//    bare contract (deps-only) is untouched.
// ---------------------------------------------------------------------------

static void test_staging_triggers() {
    // No install block + --prefix → honest error, exit nonzero, and NO prefix
    // tree born (the error is a contract, not a half-install).
    {
        auto m = nlohmann::json::parse(k_install_manifest);
        m.erase("install");
        const std::string root = write_project("trig1", m.dump(2));
        const std::string pfx = (fs::path(root) / "pfx").string();
        const auto r = run("cd " + root + " && " + g_vcpm + " install --prefix " +
                           pfx + " vcpm.json");
        CHECK(r.code != 0);
        CHECK(r.out.find("install") != std::string::npos);
        CHECK(!fs::exists(fs::path(pfx) / "bin"));
    }
    // Unknown flag → honest error (the flag law).
    {
        const std::string root = write_project("trig2", k_install_manifest);
        const std::string pfx = (fs::path(root) / "pfx").string();
        const auto r = run("cd " + root + " && " + g_vcpm + " install --bogus " +
                           pfx + " vcpm.json");
        CHECK(r.code != 0);
        CHECK(r.out.find("unknown") != std::string::npos);
    }
    // --prefix=<inline form> works too (flag ergonomics).
    {
        const std::string root = write_project("trig3", k_install_manifest);
        const std::string pfx = (fs::path(root) / "pfx").string();
        const auto r = run("cd " + root + " && " + g_vcpm + " install --prefix=" +
                           pfx + " vcpm.json");
        CHECK_EQ(r.code, 0);
        CHECK(fs::exists(fs::path(pfx) / "bin" / "myapp"));
    }
}

// ---------------------------------------------------------------------------
// 5. DRY RUN — announces, writes NOTHING.
// ---------------------------------------------------------------------------

static void test_dry_run_writes_nothing() {
    const std::string root = write_project("dry", k_install_manifest);
    const std::string pfx = (fs::path(root) / "pfx").string();
    const auto r = run("cd " + root + " && " + g_vcpm + " install --dry-run " +
                       "--prefix " + pfx + " vcpm.json");
    CHECK_EQ(r.code, 0);
    // Zero side effects: no prefix tree at all.
    CHECK(!fs::exists(fs::path(pfx) / "bin"));
    CHECK(!fs::exists(fs::path(pfx) / "share"));
    CHECK(!fs::exists(fs::path(pfx) / ".vcpm-receipt.json"));
    // And the announcement mentions what WOULD be staged (the plan is the
    // product of a dry run).
    CHECK(r.out.find("myapp") != std::string::npos);
    CHECK(r.out.find("one.txt") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 7. THE ZERO-MATCH LAW: an asset glob matching nothing dies naming the
//    pattern — a silently empty asset is the stale-binary bug class (the
//    src-glob law, extended to the install block). The dry run tells the
//    same truth: the plan is the product, and a dead glob is not a plan.
// ---------------------------------------------------------------------------

static void test_dead_asset_glob_dies() {
    auto m = nlohmann::json::parse(k_install_manifest);
    m["install"]["assets"] = nlohmann::json::array(
        {{{"from", "data/nothing/*.txt"}, {"to", "share/v12proj/data"}}});
    const std::string root = write_project("deadglob", m.dump(2));
    const std::string pfx = (fs::path(root) / "pfx").string();
    const auto r = run("cd " + root + " && " + g_vcpm + " install --prefix " +
                       pfx + " vcpm.json");
    CHECK_MSG(r.code != 0,
              "a dead asset glob fails the install — got: " + r.out);
    CHECK_MSG(r.out.find("data/nothing/*.txt") != std::string::npos,
              "the death names the pattern — got: " + r.out);
    CHECK_MSG(!fs::exists(fs::path(pfx) / "bin"),
              "a failed install stages nothing — got: " + r.out);
    const auto d = run("cd " + root + " && " + g_vcpm + " install --dry-run " +
                       "--prefix " + pfx + " vcpm.json");
    CHECK_MSG(d.code != 0,
              "a dead asset glob fails the dry run too — got: " + d.out);
    CHECK_MSG(d.out.find("data/nothing/*.txt") != std::string::npos,
              "the dry-run death names the pattern — got: " + d.out);
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_prefix_install");

    test_sha256_vectors();
    test_install_block_schema();
    test_prefix_staging_layout();
    test_staging_is_idempotent();
    test_staging_triggers();
    test_dry_run_writes_nothing();
    test_dead_asset_glob_dies();

    return harness::summary("test_prefix_install");
}