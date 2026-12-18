// tests/test_prebuilt.cpp — the closed "prebuilt" dep
// schema, and the download + SHA-256 tamper guard.
//
// Prebuilt binary release fetching. A dep may now declare a prebuilt
// binary (a Git Release / HTTP archive) instead of compiling from source:
// "prebuilt" is a NEW polymorphic source kind, mutually exclusive with
// path/git/registry. The FOUNDATION: the closed schema PARSES and
// VALIDATES. Then the download + SHA-256 verification (the tamper guard);
// the safe extraction (zip-slip defense); the graph wiring (
// resolve_one reuse); and the cache / --offline / lockfile replay.
//
// The laws pinned here:
//   1. CLOSED SOURCE KIND — "prebuilt" joins the closed source-kind set
//      (path | git | registry | prebuilt). Before the kind existed it died
//      as an unknown field; that death is what this suite pins.
//   2. MUTUAL EXCLUSIVITY — a dep names ONE source: prebuilt + path/git/
//      registry dies at parse, naming both (the kind law extended).
//   3. SHA-256 MANDATORY — an unverified download is a reproducibility
//      crime: prebuilt without "sha256" dies at parse, UNLESS it explicitly
//      carries "insecureAllowUnverified": true (the honest opt-out).
//   4. CLOSED FIELDS — the prebuilt object's members are closed; an unknown
//      field dies at parse, naming itself (the closed-schema law).
//   5. NO PKG-CONFIG CROSS-TALK — "libs"/"features" belong to the vcpkg
//      channel ALONE; a prebuilt dep links via libsPosix/libsWindows.
//   6. TOTALITY — parsing never throws; diagnostics carry file:line:col.
//
// In tests, magic numbers are evidence. Every literal below is a claim.

#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <sys/wait.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// helpers (mirror test_config's — the diagnostic IS the contract)
// ---------------------------------------------------------------------------

static bool message_contains(const std::vector<vcpm::json::error>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.message.find(needle) != std::string::npos) return true;
    return false;
}

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// A valid prebuilt dep: a URL template carrying {{os}}/{{arch}}/{{version}},
// a version pin, a per-platform sha256 map, layout subpaths, and per-platform
// link lists.
static const char* k_prebuilt_valid = R"JSON({
  "name": "fixture",
  "deps": {
    "skia": {
      "prebuilt": "https://example.com/Skia-{{os}}-{{arch}}-{{version}}.zip",
      "version": "m124",
      "sha256": {
        "linux-x64": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "windows-x64": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
      },
      "includeSubpath": ".",
      "libSubpath": "out/Release-x64",
      "libsPosix": ["skia", "skshaper"],
      "libsWindows": ["skia"],
      "stripComponents": 0
    }
  }
})JSON";

// prebuilt + path: TWO sources for one dep — a contradiction (kind law).
static const char* k_prebuilt_with_path = R"JSON({
  "name": "fixture",
  "deps": {
    "skia": {
      "prebuilt": "https://example.com/skia.zip",
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "path": "../skia"
    }
  }
})JSON";

// prebuilt with NO sha256 and NO insecure flag: an unverified download.
static const char* k_prebuilt_no_sha256 = R"JSON({
  "name": "fixture",
  "deps": {
    "skia": {
      "prebuilt": "https://example.com/skia.zip",
      "version": "m124"
    }
  }
})JSON";

// prebuilt, no sha256, but explicitly flagged insecure: LEGAL (honest opt-out).
static const char* k_prebuilt_insecure = R"JSON({
  "name": "fixture",
  "deps": {
    "skia": {
      "prebuilt": "https://example.com/skia.zip",
      "version": "m124",
      "insecureAllowUnverified": true
    }
  }
})JSON";

// An unknown field inside a prebuilt dep: the closed schema names itself.
static const char* k_prebuilt_unknown_field = R"JSON({
  "name": "fixture",
  "deps": {
    "skia": {
      "prebuilt": "https://example.com/skia.zip",
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "checksum": "md5-is-not-this-century"
    }
  }
})JSON";

// prebuilt + libs: libs belong to the vcpkg channel ALONE.
static const char* k_prebuilt_with_libs = R"JSON({
  "name": "fixture",
  "deps": {
    "skia": {
      "prebuilt": "https://example.com/skia.zip",
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "libs": ["skia"]
    }
  }
})JSON";

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

static void test_prebuilt_valid() {
    auto vr = vcpm::manifest::validate(k_prebuilt_valid, "vcpm.json");
    CHECK_MSG(vr.ok, "a valid prebuilt dep must validate");
    auto it = vr.manifest.deps.find("skia");
    CHECK_MSG(it != vr.manifest.deps.end(), "the prebuilt dep is parsed");
    if (it != vr.manifest.deps.end())
        CHECK_MSG(it->second.source_kind == "prebuilt",
                  "source_kind is \"prebuilt\"");
}

static void test_prebuilt_rejects_path_combination() {
    auto vr = vcpm::manifest::validate(k_prebuilt_with_path, "vcpm.json");
    CHECK_MSG(!vr.ok, "prebuilt + path dies");
    CHECK_MSG(message_contains(vr.errors, "contradictory"),
              "the diagnostic names the contradiction");
}

static void test_prebuilt_requires_sha256() {
    auto vr = vcpm::manifest::validate(k_prebuilt_no_sha256, "vcpm.json");
    CHECK_MSG(!vr.ok, "prebuilt without sha256 dies");
    CHECK_MSG(message_contains(vr.errors, "sha256"),
              "the diagnostic names the missing sha256");
}

static void test_prebuilt_insecure_allows_unverified() {
    auto vr = vcpm::manifest::validate(k_prebuilt_insecure, "vcpm.json");
    CHECK_MSG(vr.ok, "insecureAllowUnverified is an honest opt-out");
}

static void test_prebuilt_rejects_unknown_field() {
    auto vr = vcpm::manifest::validate(k_prebuilt_unknown_field, "vcpm.json");
    CHECK_MSG(!vr.ok, "an unknown prebuilt field dies");
    CHECK_MSG(message_contains(vr.errors, "checksum"),
              "the diagnostic names the unknown field");
}

static void test_prebuilt_rejects_libs() {
    auto vr = vcpm::manifest::validate(k_prebuilt_with_libs, "vcpm.json");
    CHECK_MSG(!vr.ok, "prebuilt + libs dies");
    CHECK_MSG(message_contains(vr.errors, "libs"),
              "the diagnostic names the vcpkg-only channel");
}

// ---------------------------------------------------------------------------
// THE PREBUILT CHANNEL — download + SHA-256 tamper guard.
//
// The subprocess laws pinned here (the recording vcpkg shim is the honest
// oracle — record-absent is direct proof vcpkg was never invoked; a
// fabricating shim is a lie, the law):
//   1. FETCH + VERIFY — `vcpm install` fetches a prebuilt dep through the
//      probed downloader (file:// — zero external network in tests) into
//      .dependencies/cache/prebuilt/<name>-<version>-<basename>, and the
//      SHA-256 pin must MATCH the downloaded bytes.
//   2. CHANNEL INDEPENDENCE — a prebuilt archive is NOT a vcpkg port: the
//      generated wire never leaks it (record-absent after install).
//   3. TAMPER GUARD — a mismatch deletes the tainted archive, dies naming
//      expected AND actual, and no lock is born.
//   4. THE INSECURE OPT-OUT — insecureAllowUnverified fetches WITHOUT a
//      digest check (the honest opt-out, honored at the wire).
//   5. THE DIGEST MAP — keyed <os>-<arch> / <triple> in the platform's OWN
//      words; no entry for the platform dies naming the dep + the keys.
//   6. URL TEMPLATING — {{version}} (and its drawn siblings) substitute at
//      fetch time; a failed download dies naming the dep + the url.
// ---------------------------------------------------------------------------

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
    char tmpl[] = "/tmp/vcpm-v25pre-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

static void rm_tree(const std::string& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
}

// The fixture archive's bytes + digest (sha256sum on this box: the digest
// is EVIDENCE — hardcoded, never computed at runtime, so a fixture drift
// dies loudly instead of silently re-pinning itself).
static const char* k_fixture_bytes = "skia prebuilt fixture bytes\n";
static const char* k_fixture_sha256 =
    "392a7cd260eab3c7d4130a9e2bb58bf1accefc2e7f7df54df53e62f07c941484";
static const char* k_wrong_sha256 =
    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";

static std::string deps_manifest(const std::string& skia_body) {
    return std::string("{\n  \"name\": \"fixture\",\n  \"deps\": {\n"
                       "    \"skia\": ") +
           skia_body + "\n  }\n}\n";
}

// The skia dep body: a url + one sha_member (plain concatenation — no raw
// strings, so the terminator trap cannot strike).
static std::string skia_body(const std::string& url,
                             const std::string& sha_member) {
    return std::string("{\"prebuilt\": \"") + url +
           "\",\n      \"version\": \"m124\",\n      " + sha_member + "}";
}

static std::string probe_word(const std::string& cmd) {
    FILE* p = popen((cmd + " 2>/dev/null").c_str(), "r");
    if (!p) return "";
    std::string out;
    char buf[256];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' ||
                            out.back() == ' ' || out.back() == '\t'))
        out.pop_back();
    return out;
}

static std::string lower_ascii(std::string s) {
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// sha256sum's output carries the FILENAME — compare the first 64 hex chars
// (the law). The digest is an INDEPENDENT oracle's word (the
// provenance law: the tool's words, never vcpm's own).
static std::string sha256_of(const std::string& path) {
    const auto r = run("sha256sum '" + path + "'");
    if (r.out.size() < 64) return "";
    return r.out.substr(0, 64);
}

// The recording vcpkg shim (records argv + exit 1 — the law). The
// install runs with the shim at PATH head and VCPKG_ROOT emptied (hermetic:
// the registry baseline probe stays out).
static proc_result run_install(const std::string& root) {
    write_file(root + "/bin/vcpkg",
               "#!/bin/sh\necho \"$@\" >> '" + root +
                   "/vcpkg-record.txt'\nexit 1\n");
    run("chmod +x '" + root + "/bin/vcpkg'");
    unsetenv("VCPKG_ROOT");
    return run("cd " + root + " && PATH=" + root + "/bin:$PATH " + g_vcpm +
               " install < /dev/null");
}

static int count_entries(const std::string& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    int n = 0;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        (void)e;
        ++n;
    }
    return n;
}

static std::string read_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// THE FIXTURE LAW EVOLVED : the fixture archive is a REAL zip now —
// the lane extracts what it verifies (fake bytes die at the extractor).
// The digest rides sha256sum at runtime (the provenance law: an independent
// oracle's word; a fabricated archive's bytes are not static, so the
// hardcoded evidence digest serves only the STATIC fixtures — the .rar).
static void write_fixture_archive(const std::string& root) {
    write_file(root + "/fixture-src/skia.txt", k_fixture_bytes);
    run("mkdir -p '" + root + "/archive-src'");
    run("cd '" + root + "/fixture-src' && zip -qr '" + root +
        "/archive-src/Skia-m124.zip' skia.txt");
}

static std::string cache_path(const std::string& root,
                              const std::string& name) {
    return root + "/.dependencies/cache/prebuilt/" + name;
}

// 1. FETCH + VERIFY: install fetches through the probed downloader (file://
//    — zero network), the pin matches, the archive lands under the pinned
//    name, and vcpkg is NEVER invoked (channel independence).
static void test_install_prebuilt_fetch_verify() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code == 0, "install of a prebuilt dep succeeds");
    CHECK_MSG(!fs::exists(root + "/vcpkg-record.txt"),
              "vcpkg was never invoked — channel independence (record-absent)");
    CHECK_MSG(fs::exists(cache_path(root, "skia-m124-Skia-m124.zip")),
              "the archive lands in the cache under the pinned name "
              "(<name>-<version>-<basename>; {{version}} substituted)");
    CHECK_MSG(fs::exists(cache_path(root, "skia-m124-Skia-m124.zip")) &&
                  read_bytes(cache_path(root, "skia-m124-Skia-m124.zip")) ==
                      read_bytes(archive),
              "the cached bytes are the fixture archive's bytes (source==cache)");
    rm_tree(root);
}

// 2. TAMPER GUARD: a mismatched pin deletes the tainted archive, dies
//    naming expected AND actual, and no lock is born.
static void test_install_prebuilt_tamper() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(
                   url, "\"sha256\": \"" + std::string(k_wrong_sha256) +
                            "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code != 0, "a sha256 mismatch dies (nonzero exit)");
    CHECK_MSG(r.out.find(k_wrong_sha256) != std::string::npos,
              "the diagnostic names the expected (pinned) digest");
    CHECK_MSG(r.out.find(sha256_of(archive)) != std::string::npos,
              "the diagnostic names the actual digest (the real archive's "
              "word, via sha256sum — computed from the fixture itself)");
    CHECK_MSG(count_entries(root + "/.dependencies/cache/prebuilt") == 0,
              "the tainted archive is deleted — zero files in the cache");
    CHECK_MSG(!fs::exists(root + "/vcpm.lock"),
              "no lock is born (the tamper dies before any lock write)");
    rm_tree(root);
}

// 3. THE INSECURE OPT-OUT: no digest, no verification — the fetch still
//    lands (the honest opt-out, honored at the wire).
static void test_install_prebuilt_insecure() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(
                   skia_body(url, "\"insecureAllowUnverified\": true")));
    const auto r = run_install(root);
    CHECK_MSG(r.code == 0,
              "insecureAllowUnverified is an honest opt-out — no digest, no "
              "death");
    CHECK_MSG(read_bytes(cache_path(root, "skia-m124-Skia-m124.zip")) ==
                  read_bytes(root + "/archive-src/Skia-m124.zip"),
              "the archive still lands");
    rm_tree(root);
}

// 4. THE DIGEST MAP: keyed <os>-<arch> in the platform's OWN words (probed,
//    never hardcoded — the law).
static void test_install_prebuilt_map_digest() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string os = lower_ascii(probe_word("uname -s"));
    const std::string arch = probe_word("uname -m");
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(
                   url, "\"sha256\": {\"" + os + "-" + arch + "\": \"" +
                            sha256_of(root + "/archive-src/Skia-m124.zip") +
                            "\"}")));
    const auto r = run_install(root);
    CHECK_MSG(r.code == 0,
              "the map pin resolves by the platform's OWN words (os-arch key)");
    CHECK_MSG(read_bytes(cache_path(root, "skia-m124-Skia-m124.zip")) ==
                  read_bytes(root + "/archive-src/Skia-m124.zip"),
              "the verified archive lands");
    rm_tree(root);
}

// 5. THE MAP'S HONEST DEATH: no entry for this platform — the dep and the
//    declared keys are named (the lying-oracle guard: the vcpkg-leak path
//    never says "windows-x64").
static void test_install_prebuilt_map_missing_key() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(
                   url, "\"sha256\": {\"windows-x64\": \"" +
                            std::string(k_fixture_sha256) + "\"}")));
    const auto r = run_install(root);
    CHECK_MSG(r.code != 0, "a map with no entry for this platform dies");
    CHECK_MSG(r.out.find("skia") != std::string::npos,
              "the death names the dep");
    CHECK_MSG(r.out.find("windows-x64") != std::string::npos,
              "the death names the declared keys");
    rm_tree(root);
}

// 6. THE FAILED DOWNLOAD: a dangling file:// url dies naming the dep and
//    the url (the probe law's honest death, one channel over).
static void test_install_prebuilt_download_failure() {
    std::string root = make_tmpdir();
    // No fixture archive written: the url dangles.
    const std::string url =
        "file://" + root + "/archive-src/nope-missing.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(
                   url, "\"sha256\": \"" + std::string(k_fixture_sha256) +
                            "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code != 0, "a failed download dies");
    CHECK_MSG(r.out.find("skia") != std::string::npos,
              "the death names the dep");
    CHECK_MSG(r.out.find("nope-missing.zip") != std::string::npos,
              "the death names the url");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// THE EXTRACTION — zip-slip-safe unpacking into the drawn root.
//
//   7. THE DRAWN LAYOUT — the verified archive unpacks into
//      .dependencies/prebuilt/<name>-<version>-<triple>/ (the triple is the
//      platform's OWN words, probed — never hardcoded).
//   8. THE ZIP-SLIP LAW — a ".." (or absolute) entry dies NAMING the
//      entry, BEFORE a byte is written: nothing escapes the root, the root
//      itself is never born. The tools' OWN strip behavior is folklore
//      (probed: unzip 6.x silently FLATTENS "../evil", rc=0 — a renamed
//      lie); vcpm's validation is the law.
//   9. THE CLOSED FORMAT SET — .tar.gz / .tar.xz / .tar.zst / .zip ride
//      their probed tools; anything else dies naming the basename AND the
//      set (the lying-oracle guard).
//
// The tainted fabricators ride python3's RAW writers: the tar/zip CLIs
// strip leading "../" at CREATION (probed) — only a raw TarInfo/writestr
// can store the lie.
// ---------------------------------------------------------------------------

static std::string probe_triple() { return probe_word("g++ -dumpmachine"); }

static std::string prebuilt_root(const std::string& root,
                                 const std::string& name_ver_triple) {
    return root + "/.dependencies/prebuilt/" + name_ver_triple;
}

static void write_fixture_tree(const std::string& dir) {
    write_file(dir + "/include/skia.h", "skia header\n");
    write_file(dir + "/lib/libskia.a", "skia lib\n");
}

static void fabricate_evil_tar(const std::string& root) {
    write_file(root + "/make_evil.py",
               "import tarfile, io, os\n"
               "os.makedirs('" + root + "/archive-src', exist_ok=True)\n"
               "with tarfile.open('" + root +
                   "/archive-src/Skia-m124.tar.gz', 'w:gz') as tf:\n"
               "    ti = tarfile.TarInfo('../escaped.txt'); ti.size = 5\n"
               "    tf.addfile(ti, io.BytesIO(b'evil\\n'))\n"
               "    ti2 = tarfile.TarInfo('ok.txt'); ti2.size = 3\n"
               "    tf.addfile(ti2, io.BytesIO(b'ok\\n'))\n");
    run("python3 '" + root + "/make_evil.py'");
}

static void fabricate_evil_zip(const std::string& root) {
    write_file(root + "/make_evil_zip.py",
               "import zipfile, os\n"
               "os.makedirs('" + root + "/archive-src', exist_ok=True)\n"
               "with zipfile.ZipFile('" + root +
                   "/archive-src/Skia-m124.zip', 'w') as zf:\n"
               "    zf.writestr('../escaped2.txt', 'evil')\n"
               "    zf.writestr('ok2.txt', 'ok')\n");
    run("python3 '" + root + "/make_evil_zip.py'");
}

// 7. THE DRAWN LAYOUT: the tar.gz unpacks into <name>-<version>-<triple>.
static void test_install_prebuilt_extract_tar_gz() {
    std::string root = make_tmpdir();
    write_fixture_tree(root + "/fixture-src");
    run("mkdir -p '" + root + "/archive-src'");
    run("tar -czf '" + root + "/archive-src/Skia-m124.tar.gz' -C '" +
        root + "/fixture-src' include lib");
    const std::string archive = root + "/archive-src/Skia-m124.tar.gz";
    const std::string url = "file://" + archive;
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install(root);
    const std::string rt = prebuilt_root(root, "skia-m124-" + probe_triple());
    CHECK_MSG(r.code == 0, "a tar.gz prebuilt dep installs");
    CHECK_MSG(read_bytes(rt + "/include/skia.h") == "skia header\n",
              "the extracted tree carries the header (root: "
              "<name>-<version>-<triple>)");
    CHECK_MSG(read_bytes(rt + "/lib/libskia.a") == "skia lib\n",
              "the extracted tree carries the lib");
    rm_tree(root);
}

// 8a. THE ZIP-SLIP LAW (tar channel): the traversal entry dies, nothing
// escapes, the root is never born.
static void test_install_prebuilt_zip_slip_tar() {
    std::string root = make_tmpdir();
    fabricate_evil_tar(root);
    const std::string archive = root + "/archive-src/Skia-m124.tar.gz";
    const std::string url = "file://" + archive;
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code != 0, "a path-traversal entry dies (nonzero exit)");
    CHECK_MSG(r.out.find("../escaped.txt") != std::string::npos,
              "the death NAMES the tainted entry");
    CHECK_MSG(!fs::exists(root + "/.dependencies/prebuilt/escaped.txt"),
              "nothing escaped the extraction root");
    CHECK_MSG(!fs::exists(prebuilt_root(root, "skia-m124-" + probe_triple())),
              "the extraction root is never born (validation precedes the "
              "first byte)");
    rm_tree(root);
}

// 8b. THE ZIP-SLIP LAW (zip channel): the same defense on the unzip
// channel — the tool's own flatten-and-survive is a renamed lie.
static void test_install_prebuilt_zip_slip_zip() {
    std::string root = make_tmpdir();
    fabricate_evil_zip(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url = "file://" + archive;
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code != 0, "a path-traversal zip entry dies");
    CHECK_MSG(r.out.find("../escaped2.txt") != std::string::npos,
              "the death NAMES the tainted entry");
    CHECK_MSG(!fs::exists(root + "/.dependencies/prebuilt/escaped2.txt"),
              "nothing escaped the extraction root");
    rm_tree(root);
}

// 9a. THE ZIP CHANNEL (happy): the zip unpacks too.
static void test_install_prebuilt_extract_zip() {
    std::string root = make_tmpdir();
    write_fixture_tree(root + "/fixture-src");
    run("mkdir -p '" + root + "/archive-src'");
    run("cd '" + root + "/fixture-src' && zip -qr '" + root +
        "/archive-src/Skia-m124.zip' include lib");
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url = "file://" + archive;
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install(root);
    const std::string rt = prebuilt_root(root, "skia-m124-" + probe_triple());
    CHECK_MSG(r.code == 0, "a zip prebuilt dep installs");
    CHECK_MSG(read_bytes(rt + "/include/skia.h") == "skia header\n",
              "the zip unpacks into the drawn root");
    rm_tree(root);
}

// 9b. THE CLOSED FORMAT SET: an unknown extension dies naming the basename
// AND the supported set.
static void test_install_prebuilt_unknown_format() {
    std::string root = make_tmpdir();
    // A STATIC fixture: the .rar carries the evidence bytes, so the
    // hardcoded digest is honest here (fetch+verify pass; the extractor
    // dies on the format).
    write_file(root + "/archive-src/Skia-m124.rar", k_fixture_bytes);
    const std::string url = "file://" + root + "/archive-src/Skia-m124.rar";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(
                   url, "\"sha256\": \"" + std::string(k_fixture_sha256) +
                            "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code != 0, "an unsupported format dies");
    CHECK_MSG(r.out.find("Skia-m124.rar") != std::string::npos,
              "the death names the basename");
    CHECK_MSG(r.out.find(".zip") != std::string::npos,
              "the death names the closed set");
    rm_tree(root);
}

// 9c. THE ZSTD CHANNEL (happy): tar --zstd rides the drawn .tar.zst.
static void test_install_prebuilt_extract_tar_zst() {
    std::string root = make_tmpdir();
    write_fixture_tree(root + "/fixture-src");
    run("mkdir -p '" + root + "/archive-src'");
    run("tar --zstd -cf '" + root +
        "/archive-src/Skia-m124.tar.zst' -C '" + root +
        "/fixture-src' include lib");
    const std::string archive = root + "/archive-src/Skia-m124.tar.zst";
    const std::string url = "file://" + archive;
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install(root);
    const std::string rt = prebuilt_root(root, "skia-m124-" + probe_triple());
    CHECK_MSG(r.code == 0, "a tar.zst prebuilt dep installs");
    CHECK_MSG(read_bytes(rt + "/include/skia.h") == "skia header\n",
              "the zstd archive unpacks");
    rm_tree(root);
}

// ---------------------------------------------------------------------------
// THE GRAPH WIRING — the extraction root feeds the SDK flag lane.
//
//  10. END-TO-END — install (fetch+verify+extract) -> build -> the app RUNS:
//      -I/-L/-l ride the edges, the archive's answer (42) reaches the
//      terminal (the family oracle: the binary runs — the flags are
//      proven by the product, not the text).
//  11. PER-TARGET SELECTIVITY — the binder target's edges carry the vendor
//      flags; the non-binder's carry NONE (the build.ninja block oracle,
//      the pattern — same idiom).
//  12. THE BYPASS LAW — envOverride: a SET env var IS the root; install
//      downloads NOTHING (no cache, no extraction), the build reads the
//      local tree, the app runs 42.
//  13. THE GLOBAL BAKE — a top-level prebuilt dep no target binds rides
//      EVERY target through ext_deps (the law extended — otherwise
//      the unbound dep would fall into the vcpkg pkg-config guard: a
//      ninja mystery the lane exists to prevent).
//
// The target's deps value "prebuilt" is the BINDING token: first-wins keeps
// the top-level spec; the association (sdk_dep_names) records the effective
// prebuilt kind. The -I needle is path-form-independent (g.root_s is "."
// for a bare `vcpm build` — the emitter's paths are root-relative).
// ---------------------------------------------------------------------------

static std::string r4_manifest(const std::string& url,
                               const std::string& dep_members,
                               const std::string& targets_json) {
    return std::string("{\n  \"name\": \"fixture\",\n  \"deps\": {\n"
                       "    \"skia\": {\"prebuilt\": \"") +
           url + "\",\n      \"version\": \"m124\",\n      " + dep_members +
           "}\n  },\n  \"targets\": " + targets_json + "\n}\n";
}

// The fake prebuilt tree: a C++ archive (both sides C++ — the mangling
// matches, no extern "C" acrobatics) + the declaring header.
static void write_prebuilt_tree(const std::string& root) {
    write_file(root + "/fixture-src/skia_answer.cpp",
               "int skia_answer() { return 42; }\n");
    write_file(root + "/fixture-src/include/skia.h",
               "#pragma once\nint skia_answer();\n");
    run("mkdir -p '" + root + "/fixture-src/lib'");
    run("cd '" + root + "/fixture-src' && g++ -c skia_answer.cpp -o "
        "skia_answer.o && ar rcs lib/libskia.a skia_answer.o");
    run("mkdir -p '" + root + "/archive-src'");
    run("tar -czf '" + root + "/archive-src/Skia-m124.tar.gz' -C '" +
        root + "/fixture-src' include lib");
}

static const char* k_app_src =
    "#include \"skia.h\"\n"
    "#include <cstdio>\n"
    "int main() { std::printf(\"%d\\n\", skia_answer()); }\n";

// The block oracle, verbatim idiom: a block = a "build ..." line
// plus its indented variable lines.
static std::vector<std::string> ninja_blocks(const std::string& path) {
    std::ifstream in(path);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    std::vector<std::string> blocks;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        const std::string line = text.substr(pos, nl - pos);
        if (line.rfind("build ", 0) == 0)
            blocks.push_back(line);
        else if (!blocks.empty() && !line.empty() && line[0] == ' ')
            blocks.back() += "\n" + line;
        pos = nl + 1;
    }
    return blocks;
}

static std::string find_block(const std::vector<std::string>& blocks,
                              const std::string& needle) {
    for (const auto& blk : blocks)
        if (blk.find(needle) != std::string::npos) return blk;
    return std::string();
}

// 10. END-TO-END: install -> build -> the app runs 42.
static void test_build_prebuilt_end_to_end() {
    std::string root = make_tmpdir();
    write_prebuilt_tree(root);
    write_file(root + "/src/app.cpp", k_app_src);
    const std::string archive = root + "/archive-src/Skia-m124.tar.gz";
    write_file(root + "/vcpm.json",
               r4_manifest("file://" + archive,
                           "\"sha256\": \"" + sha256_of(archive) +
                               "\", \"includeSubpath\": \"include\", "
                               "\"libSubpath\": \"lib\", "
                               "\"libsPosix\": [\"skia\"]",
                           "{\"app\": {\"type\": \"app\", "
                           "\"src\": [\"src/app.cpp\"], "
                           "\"deps\": {\"skia\": \"prebuilt\"}}}"));
    const auto ir = run_install(root);
    CHECK_MSG(ir.code == 0, "install of the prebuilt dep succeeds");
    const auto br = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(br.code == 0, "the build succeeds against the extraction root");
    const auto rr = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(rr.out.find("42") != std::string::npos,
              "the app RUNS — the archive's answer (42) reaches the terminal "
              "(-I/-L/-l all ride)");
    rm_tree(root);
}

// 11. PER-TARGET SELECTIVITY: the binder's edges carry the vendor flags;
// the non-binder's carry NONE (the block oracle).
static void test_build_prebuilt_selectivity() {
    std::string root = make_tmpdir();
    write_prebuilt_tree(root);
    write_file(root + "/src/binder.cpp", k_app_src);
    write_file(root + "/src/nonbinder.cpp",
               "#include <cstdio>\n"
               "int main() { std::printf(\"plain\\n\"); }\n");
    const std::string archive = root + "/archive-src/Skia-m124.tar.gz";
    write_file(root + "/vcpm.json",
               r4_manifest("file://" + archive,
                           "\"sha256\": \"" + sha256_of(archive) +
                               "\", \"includeSubpath\": \"include\", "
                               "\"libSubpath\": \"lib\", "
                               "\"libsPosix\": [\"skia\"]",
                           "{\"binder\": {\"type\": \"app\", "
                           "\"src\": [\"src/binder.cpp\"], "
                           "\"deps\": {\"skia\": \"prebuilt\"}}, "
                           "\"nonbinder\": {\"type\": \"app\", "
                           "\"src\": [\"src/nonbinder.cpp\"]}}"));
    const auto ir = run_install(root);
    CHECK_MSG(ir.code == 0, "install succeeds");
    const auto br = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(br.code == 0, "both targets build");
    const auto blocks = ninja_blocks(root + "/.build/build.ninja");
    const std::string binder_obj = find_block(blocks, ": cxx src/binder.cpp");
    const std::string plain_obj =
        find_block(blocks, ": cxx src/nonbinder.cpp");
    const std::string binder_link = find_block(blocks, "bin/binder: link");
    const std::string plain_link =
        find_block(blocks, "bin/nonbinder: link");
    CHECK_MSG(!binder_obj.empty() && !plain_obj.empty() &&
                  !binder_link.empty() && !plain_link.empty(),
              "the build graph carries all four edges");
    const std::string inc =
        ".dependencies/prebuilt/skia-m124-" + probe_triple() + "/include";
    const std::string lib =
        ".dependencies/prebuilt/skia-m124-" + probe_triple() + "/lib";
    CHECK_MSG(binder_obj.find("-I") != std::string::npos &&
                  binder_obj.find(inc) != std::string::npos,
              "the binder's compile edge carries -I<root>/include");
    CHECK_MSG(plain_obj.find(".dependencies/prebuilt") ==
                  std::string::npos &&
                  plain_obj.find("-I") == std::string::npos,
              "the non-binder's compile edge sees NO vendor path");
    CHECK_MSG(binder_link.find("-L") != std::string::npos &&
                  binder_link.find(lib) != std::string::npos &&
                  binder_link.find("-lskia") != std::string::npos,
              "the binder's link edge carries -L and -lskia");
    CHECK_MSG(plain_link.find(".dependencies/prebuilt") ==
                  std::string::npos &&
                  plain_link.find("-lskia") == std::string::npos,
              "the non-binder's link edge sees NO vendor lib");
    rm_tree(root);
}

// 12. THE BYPASS LAW: envOverride — a SET env var IS the root; install
// downloads NOTHING; the build reads the local tree; the app runs 42.
static void test_build_prebuilt_env_override_bypass() {
    std::string root = make_tmpdir();
    const std::string local = root + "/local-skia";
    write_file(local + "/include/skia.h",
               "#pragma once\nstatic inline int skia_answer() { return 42; "
               "}\n");
    write_file(root + "/src/app.cpp", k_app_src);
    // The sha256 is a placeholder (the bypass never consults it — the
    // schema still mandates a pin; 64 zeros, honestly declared).
    write_file(root + "/vcpm.json",
               r4_manifest("file://" + root + "/never-fetched.zip",
                           "\"sha256\": \"" + std::string(64, '0') +
                               "\", \"includeSubpath\": \"include\", "
                               "\"envOverride\": \"SKIA_LOCAL\"",
                           "{\"app\": {\"type\": \"app\", "
                           "\"src\": [\"src/app.cpp\"], "
                           "\"deps\": {\"skia\": \"prebuilt\"}}}"));
    setenv("SKIA_LOCAL", local.c_str(), 1);
    const auto ir = run_install(root);
    CHECK_MSG(ir.code == 0,
              "install with envOverride set succeeds (the bypass)");
    CHECK_MSG(!fs::exists(root + "/.dependencies/cache"),
              "NO download — the cache dir is never born");
    CHECK_MSG(!fs::exists(root + "/.dependencies/prebuilt"),
              "NO extraction — the local tree substitutes cleanly");
    const auto br = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(br.code == 0, "the build reads the env root");
    const auto rr = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(rr.out.find("42") != std::string::npos,
              "the app RUNS against the local tree (42)");
    unsetenv("SKIA_LOCAL");
    rm_tree(root);
}

// 13. THE GLOBAL BAKE: a top-level prebuilt dep no target binds rides EVERY
// target through ext_deps (the law extended).
static void test_build_prebuilt_global_bake() {
    std::string root = make_tmpdir();
    write_prebuilt_tree(root);
    write_file(root + "/src/app.cpp", k_app_src);
    const std::string archive = root + "/archive-src/Skia-m124.tar.gz";
    // NOTE: the target declares NO deps — the top-level dep rides the
    // global bake alone.
    write_file(root + "/vcpm.json",
               r4_manifest("file://" + archive,
                           "\"sha256\": \"" + sha256_of(archive) +
                               "\", \"includeSubpath\": \"include\", "
                               "\"libSubpath\": \"lib\", "
                               "\"libsPosix\": [\"skia\"]",
                           "{\"app\": {\"type\": \"app\", "
                           "\"src\": [\"src/app.cpp\"]}}"));
    const auto ir = run_install(root);
    CHECK_MSG(ir.code == 0, "install succeeds");
    const auto br = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(br.code == 0, "the build succeeds (the global bake rides)");
    const auto blocks = ninja_blocks(root + "/.build/build.ninja");
    const std::string inc =
        ".dependencies/prebuilt/skia-m124-" + probe_triple() + "/include";
    const std::string app_obj = find_block(blocks, ": cxx src/app.cpp");
    CHECK_MSG(!app_obj.empty() && app_obj.find(inc) != std::string::npos,
              "the unbound target's compile edge carries the baked -I");
    const auto rr = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(rr.out.find("42") != std::string::npos,
              "the app RUNS — the bake carried -L/-l too");
    rm_tree(root);
}


// ---------------------------------------------------------------------------
// CACHE, OFFLINE & LOCKFILE REPLAY — per the spec.
//
//  14. CACHE HIT — a second install is a zero-download replay: the cached
//      archive IS the evidence. The source archive is DELETED between the
//      two installs: a lane that tried to download would die on the missing
//      file (curl file:// on a dead path), so the success IS the proof.
//  15. OFFLINE CACHED — --offline succeeds against the cached archive (the
//      source is gone: any download would die).
//  16. OFFLINE MISSING — nothing cached: --offline dies fast naming the
//      missing archive AND the cache path. The SOURCE archive EXISTS here —
//      offline must NOT download it (the flag's word is the law).
//  17. LOCK RECORDED — the verified evidence rides vcpm.lock: the prebuilt
//      channel carries {version, the RESOLVED url, the verified sha256}.
//  18. CONTRADICTION — the lock's recorded pin is the evidence of the last
//      verified resolution; a manifest digest contradicting it dies fast
//      naming BOTH — before any fetch (the declaration's honesty, not the
//      bytes'). The tamper law stays the bytes' law; this one is the pin's.
// ---------------------------------------------------------------------------

static proc_result run_install_offline(const std::string& root) {
    write_file(root + "/bin/vcpkg",
               "#!/bin/sh\necho \"$@\" >> '" + root +
                   "/vcpkg-record.txt'\nexit 1\n");
    run("chmod +x '" + root + "/bin/vcpkg'");
    unsetenv("VCPKG_ROOT");
    return run("cd " + root + " && PATH=" + root + "/bin:$PATH " + g_vcpm +
               " install --offline < /dev/null");
}

// 14. THE CACHE-HIT LAW.
static void test_install_prebuilt_cache_hit() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto first = run_install(root);
    CHECK_MSG(first.code == 0, "the first install succeeds");
    run("rm '" + archive + "'"); // the source dies — a download would die too
    const auto second = run_install(root);
    CHECK_MSG(second.code == 0,
              "the second install is a CACHE HIT — zero downloads (the "
              "source archive is gone; a download would fail)");
    CHECK_MSG(fs::exists(root + "/.dependencies/prebuilt/skia-m124-" +
                         probe_triple() + "/skia.txt"),
              "the extraction root is reborn from the cache (fresh-root law)");
    rm_tree(root);
}

// 15. THE OFFLINE LAW: success against the cache.
static void test_install_prebuilt_offline_cached() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto first = run_install(root);
    CHECK_MSG(first.code == 0, "the first install succeeds");
    run("rm '" + archive + "'");
    const auto off = run_install_offline(root);
    CHECK_MSG(off.code == 0,
              "--offline succeeds against the cached archive (zero downloads)");
    rm_tree(root);
}

// 16. THE OFFLINE LAW's honest death: nothing cached.
static void test_install_prebuilt_offline_missing() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto r = run_install_offline(root);
    CHECK_MSG(r.code != 0,
              "--offline dies fast with nothing cached (the source archive "
              "exists — offline must NOT download it)");
    CHECK_MSG(r.out.find("--offline") != std::string::npos &&
                  r.out.find(".dependencies/cache/prebuilt") !=
                      std::string::npos,
              "the death names --offline AND the cache path");
    rm_tree(root);
}

// 17. THE LOCK's PREBUILT CHANNEL: verified evidence rides vcpm.lock.
static void test_install_prebuilt_lock_recorded() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    const std::string digest = sha256_of(archive);
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" + digest + "\"")));
    const auto r = run_install(root);
    CHECK_MSG(r.code == 0, "the install succeeds");
    CHECK_MSG(fs::exists(root + "/vcpm.lock"),
              "the lock is born from verified prebuilt evidence");
    const std::string lock = read_bytes(root + "/vcpm.lock");
    CHECK_MSG(lock.find("\"prebuilt\"") != std::string::npos &&
                  lock.find("skia") != std::string::npos,
              "the lock carries the prebuilt channel with the dep's name");
    CHECK_MSG(lock.find("file://" + root + "/archive-src/Skia-m124.zip") !=
                  std::string::npos &&
                  lock.find(digest) != std::string::npos &&
                  lock.find("m124") != std::string::npos,
              "the pin carries the RESOLVED url ({{version}} substituted), "
              "the verified digest, and the version");
    rm_tree(root);
}

// 18. THE CONTRADICTION LAW: manifest vs lock, death before any fetch.
static void test_install_prebuilt_lock_contradiction() {
    std::string root = make_tmpdir();
    write_fixture_archive(root);
    const std::string archive = root + "/archive-src/Skia-m124.zip";
    const std::string url =
        "file://" + root + "/archive-src/Skia-{{version}}.zip";
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                sha256_of(archive) + "\"")));
    const auto first = run_install(root);
    CHECK_MSG(first.code == 0, "the first install succeeds (the lock born)");
    // The manifest drifts: a DIFFERENT valid hex pin.
    write_file(root + "/vcpm.json",
               deps_manifest(skia_body(url, "\"sha256\": \"" +
                                                std::string(k_wrong_sha256) +
                                                "\"")));
    const auto second = run_install(root);
    CHECK_MSG(second.code != 0,
              "a manifest/lock sha256 contradiction dies (nonzero exit)");
    CHECK_MSG(second.out.find("contradicts") != std::string::npos &&
                  second.out.find(k_wrong_sha256) != std::string::npos &&
                  second.out.find(sha256_of(archive)) != std::string::npos,
              "the death names the contradiction AND both digests (the "
              "lock's record vs the manifest's demand)");
    rm_tree(root);
}

// 19. THE DOCTOR LEAK LAW — `vcpm doctor` authors the SAME generated
// .dependencies/vcpkg.json install would ("one channel, no drift"). A
// non-vcpkg-channel dep — a prebuilt archive, a vendor SDK — is NOT a vcpkg
// port; its name must never ride the wire. Before the fix, doctor never ran
// the prebuilt channel, so the dep's name leaked into vcpkg.json as a bare
// port (the aseprite/skia case). Doctor fetches NOTHING: it simply keeps
// non-vcpkg-channel deps OFF the wire, exactly as install's erasures do.
static void test_doctor_does_not_leak_non_vcpkg_channel_deps() {
    std::string root = make_tmpdir();
    // One manifest, three channels: a prebuilt archive (skia), a vendor SDK
    // (mysdk), and a plain vcpkg dep (zstd). Doctor must keep the vcpkg dep
    // and erase both non-vcpkg channels from the wire.
    write_file(root + "/vcpm.json",
               std::string("{\n"
                           "  \"name\": \"fixture\",\n"
                           "  \"sdks\": {\n"
                           "    \"mysdk\": {\"env\": [\"MYSDK_ROOT\"], "
                           "\"includeSubpath\": \"include\", "
                           "\"libSubpath\": \"lib\", "
                           "\"libsPosix\": [\"mysdk\"]}\n"
                           "  },\n"
                           "  \"deps\": {\n"
                           "    \"skia\": {\n"
                           "      \"prebuilt\": "
                           "\"file:///nonexistent-skia.zip\",\n"
                           "      \"version\": \"m124\",\n"
                           "      \"sha256\": \"") +
               std::string(64, 'a') +
               std::string("\",\n      \"libsPosix\": [\"skia\"]\n    },\n"
                           "    \"mysdk\": \"sdk\",\n"
                           "    \"zstd\": \"*\"\n  }\n}\n"));
    // The doctor spy: the dry-run oracle exits 0 with an EMPTY plan (no ports
    // -> no capabilities -> no missing prerequisites). Doctor's verdict is not
    // the subject; the generated wire is.
    write_file(root + "/bin/vcpkg",
               "#!/bin/sh\n"
               "echo 'The following packages will be built and installed:'\n"
               "exit 0\n");
    run("chmod +x '" + root + "/bin/vcpkg'");
    unsetenv("VCPKG_ROOT"); // hermetic: no registry baseline, no version DB
    const auto r =
        run("cd " + root + " && PATH=" + root + "/bin:$PATH " + g_vcpm +
            " doctor < /dev/null");
    (void)r;
    const std::string gen = read_bytes(root + "/.dependencies/vcpkg.json");
    CHECK_MSG(!gen.empty(), "doctor wrote the generated vcpkg.json");
    CHECK_MSG(gen.find("skia") == std::string::npos,
              "doctor's vcpkg.json does not leak the prebuilt dep as a port");
    CHECK_MSG(gen.find("mysdk") == std::string::npos,
              "doctor's vcpkg.json does not leak the sdk dep as a port");
    CHECK_MSG(gen.find("zstd") != std::string::npos,
              "doctor's vcpkg.json still carries the vcpkg-channel dep");
    rm_tree(root);
}


int main(int argc, char** argv) {
    if (argc > 1) {
        // The CLI path must be ABSOLUTE: fixtures cd into /tmp roots, where a
        // relative "build/vcpm" would vanish (house idiom, every suite).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_prebuilt_valid();
    test_prebuilt_rejects_path_combination();
    test_prebuilt_requires_sha256();
    test_prebuilt_insecure_allows_unverified();
    test_prebuilt_rejects_unknown_field();
    test_prebuilt_rejects_libs();
    test_install_prebuilt_fetch_verify();
    test_install_prebuilt_tamper();
    test_install_prebuilt_insecure();
    test_install_prebuilt_map_digest();
    test_install_prebuilt_map_missing_key();
    test_install_prebuilt_download_failure();
    test_install_prebuilt_extract_tar_gz();
    test_install_prebuilt_zip_slip_tar();
    test_install_prebuilt_zip_slip_zip();
    test_install_prebuilt_extract_zip();
    test_install_prebuilt_unknown_format();
    test_install_prebuilt_extract_tar_zst();
    test_build_prebuilt_end_to_end();
    test_build_prebuilt_selectivity();
    test_build_prebuilt_env_override_bypass();
    test_build_prebuilt_global_bake();
    test_install_prebuilt_cache_hit();
    test_install_prebuilt_offline_cached();
    test_install_prebuilt_offline_missing();
    test_install_prebuilt_lock_recorded();
    test_install_prebuilt_lock_contradiction();
    test_doctor_does_not_leak_non_vcpkg_channel_deps();
    return harness::summary("test_prebuilt");
}