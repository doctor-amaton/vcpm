// tests/test_v20_export.cpp — V20: the IDE export (first cut: the IR).
//
// THE CANONICAL JSON IR (V20-R1): `vcpm export <ide> --out <dir>` lowers
// the RESOLVED graph (V13 merges, V14 when-fold, the platform identity)
// into a deterministic JSON IR at <dir>/export-ir.json: project (name,
// version, triple, os, arch, guid), targets (sorted app/lib/test entries
// with guids + 24-char hex xcodeIds, grouped sources cxx/cc/asm/headers,
// defines, includeDirs, systemLibs, projectDeps), and the pre-computed
// virtual folder tree (path, parentId, guid, xcodeId, childFolderIds,
// childFileIds — zero template recursion).
//
// THE DETERMINISM LAW (the spec's own word): every GUID is a UUIDv5
// derived from (project_name + target_name + ...) via SHA-1, every xcodeId
// is the first 24 hex chars of SHA-256 over (project + target + path) —
// so two runs are BYTE-IDENTICAL (pinned: the hashes of both exports
// match). The IDE bundle rendering (vs2022/xcode templates) lands at
// later rungs; R1 pins the IR the templates will consume.
//
// THE SHA-1 LAW: UUIDv5 needs SHA-1 (RFC 4122) — the classic NIST vectors
// are pinned ("" and "abc"): the implementation is evidence, not faith.
//
// THE TEMPLATE ENGINE + BUNDLE RENDERING (V20-R2): export renders a
// multi-file IDE bundle from the IR — {{interp}}, {{#each}}, {{#if}},
// filters (|xml |plist |winpath |posixpath); a bundle is a directory with
// a closed-shape bundle.json; per-target files ("each") render once per
// item. THE COMMANDER'S LAW: no template lives in this repo — the test IS
// a bundle; absent bundles die honestly naming the search path.

#include "harness.hpp"
#include "vcpm/export_ir.hpp"
#include "vcpm/sha1.hpp"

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
    // pclose RETURNS the wait status — the ECHILD trap stays dead here.
    int st = pclose(p);
    int code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    return {code, out};
}

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

static void write_file(const std::string& path, const std::string& content) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
}

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// ---------------------------------------------------------------------------
// 0. THE SHA-1 LAW — the NIST vectors, pinned
// ---------------------------------------------------------------------------

static void test_sha1_vectors() {
    // RFC 3174 / FIPS 180-4 §8.2: the classic test vectors.
    CHECK_EQ(vcpm::sha1::hex(""),
             std::string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK_EQ(vcpm::sha1::hex("abc"),
             std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
    // The 56-byte boundary case (the padding's second block). The digest
    // is the two machine oracles' own words (sha1sum + hashlib agree:
    // 84983e44...) — a remembered "NIST vector" that disagreed with the
    // box was folklore; the box is the oracle.
    CHECK_EQ(vcpm::sha1::hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             std::string("84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
}

// ---------------------------------------------------------------------------
// 1. THE IR — determinism, ID laws, sources, folders
// ---------------------------------------------------------------------------

static void test_export_ir() {
    const std::string root = "/tmp/vcpm-v20-export";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET"); // hermetic

    // The fixture: an app + a lib + a test, NESTED source directories (the
    // folder tree's prey), defines, warnings.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "ideexport",
  "version": "1.0.0",
  "std": "c++20",
  "warnings": true,
  "defines": ["EXPORT_PROBE=1"],
  "targets": {
    "myapp": { "type": "app", "src": ["src/*.cpp", "src/mathlib/*.cpp"],
               "deps": ["mylib"] },
    "mylib": { "type": "lib", "src": ["src/mathlib/*.cpp"],
               "publicIncludeDirs": ["include"] },
    "mytest": { "type": "test", "src": ["tests/*.cpp"] }
  }
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/src/mathlib/add.cpp", "int add(int a, int b) { return a + b; }\n");
    write_file(root + "/include/ideexport/mylib.hpp", "#pragma once\n");
    write_file(root + "/tests/smoke.cpp", "int main() { return 0; }\n");

    // The minimal bundle — R2's LAW: export renders a bundle, so the IR
    // fixture carries one (the repo ships NO templates: the Commander's
    // ruling — templates live outside, separate maintainers; the test IS
    // a bundle). The IR bytes are the pinned product here; the bundle's
    // own rendering is pinned by test_template_engine.
    write_file(root + "/bundle/bundle.json", R"JSON({
  "files": [{"out": "{{project.name}}.ide", "template": "stub.tmpl"}]
})JSON");
    write_file(root + "/bundle/stub.tmpl", "ir-only fixture\n");

    // t1: the export writes the IR.
    const auto e1 = run("cd '" + root + "' && '" + g_vcpm +
                        "' export vs2022 --template-dir '" + root +
                        "/bundle' --out '" + root + "/ide1'");
    CHECK_MSG(e1.code == 0,
              "vcpm export vs2022 writes the IR — got: " + trim(e1.out));
    CHECK_MSG(fs::exists(root + "/ide1/export-ir.json"),
              "the IR lands at <out>/export-ir.json");

    // t2: THE DETERMINISM LAW — a second export is byte-identical.
    const auto e2 = run("cd '" + root + "' && '" + g_vcpm +
                        "' export xcode --template-dir '" + root +
                        "/bundle' --out '" + root + "/ide2'");
    const std::string ir1 = read_file(root + "/ide1/export-ir.json");
    const std::string ir2 = read_file(root + "/ide2/export-ir.json");
    CHECK_MSG(e2.code == 0 && ir1 == ir2 && !ir1.empty(),
              "two exports are byte-identical (the determinism law)");

    // t3: the project block carries the platform's OWN words + a UUIDv5.
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(ir1);
    } catch (...) {
        doc = nlohmann::json::object();
    }
    CHECK_MSG(doc.contains("project") && doc["project"].contains("name") &&
                  doc["project"]["name"] == "ideexport" &&
                  doc["project"].contains("version") &&
                  doc["project"]["version"] == "1.0.0" &&
                  doc["project"].contains("triple") &&
                  doc["project"].contains("os") &&
                  doc["project"].contains("arch") &&
                  doc["project"].contains("guid"),
              "the project block carries name/version/triple/os/arch/guid");
    // The UUIDv5 shape: 8-4-4-4-12, the version nibble is '5', the variant
    // nibble is 8/9/a/b (RFC 4122 §4.1.3 — the bits, not the hope).
    const std::string pguid =
        doc["project"].contains("guid") ? doc["project"]["guid"].get<std::string>()
                                        : std::string();
    const bool uuid_shape =
        pguid.size() == 36 && pguid[8] == '-' && pguid[13] == '-' &&
        pguid[18] == '-' && pguid[23] == '-' && pguid[14] == '5' &&
        contains(std::string("89ab"), pguid.substr(19, 1));
    CHECK_MSG(uuid_shape, "the project guid is a UUIDv5 — got: " + pguid);

    // t4: the targets are sorted app/lib/test entries with guids + 24-char
    // hex xcodeIds, and the sources classify by extension.
    CHECK_MSG(doc.contains("targets") && doc["targets"].is_array() &&
                  doc["targets"].size() == 3,
              "the IR carries three targets");
    bool ids_ok = true;
    if (doc.contains("targets")) {
        std::vector<std::string> names;
        for (const auto& t : doc["targets"]) {
            names.push_back(t.value("name", ""));
            const std::string g = t.value("guid", "");
            const std::string x = t.value("xcodeId", "");
            if (g.size() != 36 || x.size() != 24) ids_ok = false;
            for (char c : x)
                if (!std::isxdigit(static_cast<unsigned char>(c)))
                    ids_ok = false;
        }
        const std::vector<std::string> want = {"myapp", "mylib", "mytest"};
        ids_ok = ids_ok && names == want; // sorted, the complete set
    }
    CHECK_MSG(ids_ok, "targets are sorted with valid guids + xcodeIds");

    // t5: the source grouping — cxx carries the .cpp files (nested
    // directories included), sorted.
    bool src_ok = false;
    if (doc.contains("targets")) {
        for (const auto& t : doc["targets"]) {
            if (t.value("name", "") != "myapp") continue;
            const auto& cxx = t["sources"]["cxx"];
            bool has_main = false, has_add = false;
            for (const auto& s : cxx) {
                if (s == "src/main.cpp") has_main = true;
                if (s == "src/mathlib/add.cpp") has_add = true;
            }
            src_ok = cxx.size() == 2 && has_main && has_add;
        }
    }
    CHECK_MSG(src_ok, "the app's cxx sources carry the nested files");

    // t6: the folder tree — "src" and "src/mathlib" exist, the parent link
    // is honest, and the file ids ride the leaf folder.
    bool folders_ok = true;
    bool has_src = false, has_mathlib = false;
    if (doc.contains("folders") && doc["folders"].is_array()) {
        for (const auto& f : doc["folders"]) {
            const std::string p = f.value("path", "");
            if (p == "src") {
                has_src = true;
                if (f.value("parentId", "?") != "") folders_ok = false;
            }
            if (p == "src/mathlib") {
                has_mathlib = true;
                if (f.value("parentId", "?") != "src") folders_ok = false;
                if (!f.contains("childFileIds") ||
                    f["childFileIds"].size() != 1)
                    folders_ok = false;
            }
        }
    }
    folders_ok = folders_ok && has_src && has_mathlib;
    CHECK_MSG(folders_ok, "the folder tree links parents + file ids");

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 2. THE HONEST DEATHS — the closed IDE set, the required --out
// ---------------------------------------------------------------------------

static void test_export_honest_deaths() {
    const std::string root = "/tmp/vcpm-v20-deaths";
    fs::remove_all(root);
    fs::create_directories(root);
    unsetenv("VCPM_TARGET");
    write_file(root + "/vcpm.json", R"JSON({
  "name": "deathexport",
  "std": "c++20",
  "targets": { "app": { "type": "app", "src": ["src/main.cpp"] } }
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");

    // (a) an unknown IDE dies naming the closed set.
    const auto a = run("cd '" + root + "' && '" + g_vcpm +
                       "' export eclipse --out '" + root + "/ide'");
    CHECK_MSG(a.code != 0 && contains(a.out, "vs2022") &&
                  contains(a.out, "xcode"),
              "an unknown IDE dies naming the closed set — got: " +
                  trim(a.out));

    // (b) --out is REQUIRED (the bundle needs a home; a silent default is
    // a lie).
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' export vs2022");
    CHECK_MSG(b.code != 0 && contains(b.out, "out"),
              "export without --out dies honestly — got: " + trim(b.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 3. THE TEMPLATE ENGINE + BUNDLE RENDERING (R2)
// ---------------------------------------------------------------------------
//
// THE COMMANDER'S LAW: NO TEMPLATE lives in this repo — templates ride a
// separate repo with separate maintainers (~/.local/share/vcpm/templates
// on an average install; $VCPM_TEMPLATE_PATH for foreign locations). The
// TEST is a bundle: fixture-written templates pin the engine end to end.
//
// THE ENGINE (src/vcpm/template.hpp, zero dependencies):
//   {{path.to.value}}   interpolation (dot paths; "." = the item)
//   {{#each path}}...{{/each}}   iteration (the item context, nesting-aware)
//   {{#if path}}...{{/if}}       truthiness (non-empty string/array/true)
//   filters: | xml | plist | winpath | posixpath
// A bundle is a directory: bundle.json (closed shape: {"files": [{"out",
// "template", "each"?}]}) + the template files. "each" renders the file
// ONCE PER ITEM of the named IR array, with the item as the context.
// Search order: --template-dir (the bundle itself) > $VCPM_TEMPLATE_PATH/
// <ide> > ~/.local/share/vcpm/templates/<ide>. Absent: the honest death
// naming the search path — never a silent IR-only export.

static void test_template_engine() {
    const std::string root = "/tmp/vcpm-v20-engine";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_TEMPLATE_PATH");

    write_file(root + "/vcpm.json", R"JSON({
  "name": "ideexport",
  "version": "1.0.0",
  "std": "c++20",
  "warnings": true,
  "defines": ["ESCAPE=<a&b>"],
  "targets": {
    "myapp": { "type": "app", "src": ["src/*.cpp", "src/mathlib/*.cpp"] },
    "mylib": { "type": "lib", "src": ["src/mathlib/*.cpp"] },
    "mytest": { "type": "test", "src": ["tests/*.cpp"] }
  }
})JSON");
    write_file(root + "/src/main.cpp", "int main() { return 0; }\n");
    write_file(root + "/src/mathlib/add.cpp", "int add(int a, int b) { return a + b; }\n");
    write_file(root + "/tests/smoke.cpp", "int main() { return 0; }\n");

    // The bundle: one project-level file (interpolation + #each at the
    // ROOT context) + one per-target file (the item context, #if, nested
    // #each, the xml filter).
    write_file(root + "/bundle/bundle.json", R"JSON({
  "files": [
    {"out": "{{project.name}}.sln", "template": "sln.tmpl"},
    {"out": "{{name}}.vcxproj", "template": "vcxproj.tmpl", "each": "targets"}
  ]
})JSON");
    write_file(root + "/bundle/sln.tmpl",
               "Solution = {{project.name}}\n"
               "Version = {{project.version}}\n"
               "{{#each targets}}TARGET={{name}} TYPE={{type}}\n"
               "{{/each}}");
    write_file(root + "/bundle/vcxproj.tmpl",
               "<Project Name=\"{{name}}\" GUID=\"{{guid}}\">\n"
               "{{#if warnings}}<Warnings>TreatAsError</Warnings>\n"
               "{{/if}}"
               "{{#each sources.cxx}}<Compile>{{. | xml}}</Compile>\n"
               "{{/each}}"
               "{{#each defines}}<Define>{{. | xml}}</Define>\n"
               "{{/each}}"
               "</Project>\n");

    // t1: the export renders the bundle.
    const auto e = run("cd '" + root + "' && '" + g_vcpm +
                       "' export vs2022 --template-dir '" + root +
                       "/bundle' --out '" + root + "/ide'");
    CHECK_MSG(e.code == 0,
              "the bundle export succeeds — got: " + trim(e.out));

    // t2: the project-level file renders — interpolation + #each at the
    // root context (one line per target).
    const std::string sln = read_file(root + "/ide/ideexport.sln");
    CHECK_MSG(contains(sln, "Solution = ideexport") &&
                  contains(sln, "Version = 1.0.0") &&
                  contains(sln, "TARGET=myapp TYPE=app") &&
                  contains(sln, "TARGET=mylib TYPE=lib") &&
                  contains(sln, "TARGET=mytest TYPE=test"),
              "the .sln carries the project + every target — got: " + sln);

    // t3: the per-target files render — "each": "targets" yields ONE file
    // per target, the item context drives {{name}}/{{guid}}, #if fires on
    // warnings, the nested #each walks sources.cxx, and the xml filter
    // escapes the defines ("<a&b>" → "&lt;a&amp;b&gt;").
    const std::string app = read_file(root + "/ide/myapp.vcxproj");
    CHECK_MSG(contains(app, "<Project Name=\"myapp\"") &&
                  contains(app, "<Warnings>TreatAsError</Warnings>") &&
                  contains(app, "<Compile>src/main.cpp</Compile>") &&
                  contains(app, "<Compile>src/mathlib/add.cpp</Compile>") &&
                  contains(app, "<Define>ESCAPE=&lt;a&amp;b&gt;</Define>"),
              "myapp.vcxproj carries name/warnings/sources/escaped defines — got: " +
                  app);
    CHECK_MSG(fs::exists(root + "/ide/mylib.vcxproj") &&
                  fs::exists(root + "/ide/mytest.vcxproj"),
              "every target got its own .vcxproj");

    // t4: THE DETERMINISM LAW — a second render is byte-identical.
    run("cd '" + root + "' && '" + g_vcpm +
        "' export vs2022 --template-dir '" + root +
        "/bundle' --out '" + root + "/ide2'");
    const bool identical =
        read_file(root + "/ide2/ideexport.sln") == sln &&
        read_file(root + "/ide2/myapp.vcxproj") == app &&
        read_file(root + "/ide2/mylib.vcxproj") ==
            read_file(root + "/ide/mylib.vcxproj");
    CHECK_MSG(identical, "a second export is byte-identical");

    // t5: THE HONEST DEATH — no bundle anywhere (hermetic HOME, no env,
    // no flag). The death names the search path, never a silent IR-only
    // export.
    write_file(root + "/fakehome/.keep", "");
    const auto d = run("cd '" + root + "' && HOME='" + root +
                       "/fakehome' '" + g_vcpm +
                       "' export vs2022 --out '" + root + "/ide3'");
    CHECK_MSG(d.code != 0 && contains(d.out, "vs2022") &&
                  contains(d.out, "template"),
              "a missing bundle dies naming the search path — got: " +
                  trim(d.out));

    // t6: a MALFORMED bundle dies honestly (the closed shape: "template"
    // is required — a file without it is a lie).
    write_file(root + "/badbundle/bundle.json", R"JSON({
  "files": [{"out": "{{project.name}}.sln"}]
})JSON");
    const auto b = run("cd '" + root + "' && '" + g_vcpm +
                       "' export vs2022 --template-dir '" + root +
                       "/badbundle' --out '" + root + "/ide4'");
    CHECK_MSG(b.code != 0 && contains(b.out, "template"),
              "a malformed bundle dies honestly — got: " + trim(b.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_sha1_vectors();
    test_export_ir();
    test_export_honest_deaths();
    test_template_engine();
    return harness::summary("test_v20_export");
}