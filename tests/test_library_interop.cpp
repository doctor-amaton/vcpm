// tests/test_library_interop.cpp — library ecosystem interop.
//
// The laws pinned here, each a claim the implementation must honor:
//   1. CONFIGURE PROBES — a top-level "probes" {header, checks} runs small
//      compile/link measurements against the ACTIVE toolchain (the axis
//      profile when present — never blindly the host). Each check carries a
//      "define" name and ONE probe kind (hasHeader | hasSymbol | compiles —
//      CAMELCASE LAW: the wire keys are multi-word, so they ride camelCase;
//      "headers" — optional preincludes — rides any check). The generated
//      header lands at <build_dir>/generated/<header> ("#define <NAME> 1" /
//      "/* #undef <NAME> */" lines), and the generated dir rides EVERY
//      compiled target's include path (the defines precedent: custom targets
//      are structurally excluded). A probe that FAILS measures as undef —
//      it never kills the build (measurement, not gate). The schema is
//      closed: unknown check members die at parse naming the field; two
//      probe kinds in one check die naming both; a check without "define"
//      dies; a non-array "checks" dies.
//   2. THE CONSISTENCY LAW — a probe's verdict is MEASURED against the
//      active toolchain, never assumed: whatever the machine says, the
//      record is honest. The app reports each macro's state and the header
//      must AGREE with it. Deterministic claims (a header that exists on
//      Linux, a header that exists nowhere) are pinned directly.
//   3. PKG-CONFIG EXPORT — `vcpm install --prefix <pfx>` emits
//      <pfx>/lib/pkgconfig/<name>.pc for EVERY installed lib target:
//      `prefix=<abs>`, `Version: <manifest version>`,
//      `Cflags: -I${prefix}/include/<name>` (the lib's public-header
//      namespace, staged as <pfx>/include/<name>/),
//      `Libs: -L${prefix}/lib -l<name>`. No fabricated Requires: for a
//      dep-free lib (the mapping channel demands a resolvable external dep
//      first — a future failing test's job). Apps get no .pc: pkg-config is
//      the LIBRARY contract. The receipt lists the .pc (every staged file
//      is receipted — law — so uninstall removal is free). THE PROOF
//      (the spec's own): a downstream NON-vcpm consumer compiles+links
//      via `pkg-config --cflags --libs` + raw g++ and RUNS. Dry-run
//      announces the .pc and writes NOTHING (the zero-side-effect law).
//      THE VERSION LAW: pkgconf 3.x SKIPS a .pc that declares no `Version:`
//      field (probed on this box: /usr/bin/pkg-config is pkgconf 3.0.11 —
//      "file does not declare a `Version' field / skipping
//      invalid file"). The export therefore always stamps one, from the
//      top-level "version" field (the spec's own manifest example
//      declares it); an undeclared version stamps 0.0.0 (the semver
//      convention for "no version yet") — a Version-less .pc is an INVALID
//      .pc, so the fallback is a law, not a nicety. "version" is a string
//      field like every other: a non-string dies at parse naming the field.
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include <sys/wait.h>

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

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' ||
                     s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                     s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

// First line of `text` that starts with `prefix` ("" if none). The .pc
// shape claims are line-anchored: a value riding the wrong line is a lie.
static std::string line_starting(const std::string& text,
                                 const std::string& prefix) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        if (line.rfind(prefix, 0) == 0) return line;
    return "";
}

// ---------------------------------------------------------------------------
// 1. CONFIGURE PROBES — the measurement, not the gate
// ---------------------------------------------------------------------------

static void test_configure_probes() {
    const std::string root = "/tmp/vcpm-v15-probes";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");

    write_file(root + "/vcpm.json", R"JSON({
  "name": "probee",
  "std": "c++20",
  "probes": {
    "header": "vcpm_config.h",
    "checks": [
      { "define": "HAVE_SYS_EPOLL_H", "hasHeader": "sys/epoll.h" },
      { "define": "HAVE_NO_SUCH_HEADER_V15", "hasHeader": "no/such/header_v15.h" },
      { "define": "HAVE_MEMFD_CREATE", "hasSymbol": "memfd_create", "headers": ["sys/mman.h"] },
      { "define": "HAVE_GETPID_V15", "hasSymbol": "getpid", "headers": ["unistd.h"] },
      { "define": "HAVE_AVX2", "compiles": "#include <immintrin.h>\nstatic int probe_v15_avx2(){ return 0; }" }
    ]
  },
  "targets": {
    "app": { "type": "app", "src": ["app.cpp"] }
  }
})JSON");
    // The app REPORTS each macro's measured state — the consistency oracle.
    write_file(root + "/app.cpp", R"CPP(#include <cstdio>
#include "vcpm_config.h"
static const char* st(bool on) { return on ? "on" : "off"; }
int main() {
#ifdef HAVE_SYS_EPOLL_H
    std::printf("epoll:%s\n", st(true));
#else
    std::printf("epoll:%s\n", st(false));
#endif
#ifdef HAVE_NO_SUCH_HEADER_V15
    std::printf("missing:%s\n", st(true));
#else
    std::printf("missing:%s\n", st(false));
#endif
#ifdef HAVE_MEMFD_CREATE
    std::printf("memfd:%s\n", st(true));
#else
    std::printf("memfd:%s\n", st(false));
#endif
#ifdef HAVE_GETPID_V15
    std::printf("getpid:%s\n", st(true));
#else
    std::printf("getpid:%s\n", st(false));
#endif
#ifdef HAVE_AVX2
    std::printf("avx2:%s\n", st(true));
#else
    std::printf("avx2:%s\n", st(false));
#endif
    return 0;
}
)CPP");

    // 1. THE MEASUREMENT: the build lives, the app runs, and the record is
    //    honest — epoll's header exists on Linux, the nonexistent one
    //    exists NOWHERE (the deterministic claims, pinned directly).
    const auto b1 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b1.code == 0, "the probe build succeeds — got: " + trim(b1.out));
    const auto r1 = run("'" + root + "/.build/bin/app'");
    const std::string hdr = read_file(root + "/.build/generated/vcpm_config.h");
    // epoll's header is Linux's own — the verdict is MEASURED, and the
    // measurement depends on the box: macOS has no sys/epoll.h, and
    // "off" is its honest answer. The deterministic claims are pinned per
    // platform; never assumed.
#if defined(__linux__)
    CHECK_MSG(r1.code == 0 && contains(r1.out, "epoll:on"),
              "the measured macro rides the app — got: " + trim(r1.out));
#else
    CHECK_MSG(r1.code == 0 && contains(r1.out, "epoll:off"),
              "the measured macro rides the app — got: " + trim(r1.out));
#endif
    CHECK_MSG(contains(r1.out, "missing:off"),
              "the nonexistent header measures off — got: " + trim(r1.out));
    // getpid: declared by unistd.h on every POSIX system and linked by
    // every libc — the verdict is deterministic, so pin it directly. A
    // hasSymbol probe whose preincluded header ALREADY declares the symbol
    // must not die on the declaration collision: the symbol links, so the
    // measurement is on. (The collision class: glibc's sys/mman.h declares
    // memfd_create; a self-declared extern "C" twin conflicts with it.)
    CHECK_MSG(contains(r1.out, "getpid:on"),
              "a symbol declared by its preincluded header measures on — got: " +
                  trim(r1.out));
    CHECK_MSG(contains(hdr, "#define HAVE_GETPID_V15 1"),
              "the header records the getpid verdict — got: " + trim(hdr));

    // 2. THE HEADER: deterministic #define/#undef lines at the generated
    //    path (native: .build/generated/, the build_dir law), and the
    //    compile-DB law extends: the generated dir rides the compile DB's
    //    include path.
    CHECK_MSG(!hdr.empty(), "the generated header exists");
#if defined(__linux__)
    CHECK_MSG(contains(hdr, "#define HAVE_SYS_EPOLL_H 1") &&
                  contains(hdr, "/* #undef HAVE_NO_SUCH_HEADER_V15 */"),
              "the header records both verdicts — got: " + trim(hdr));
#else
    CHECK_MSG(contains(hdr, "/* #undef HAVE_SYS_EPOLL_H */") &&
                  contains(hdr, "/* #undef HAVE_NO_SUCH_HEADER_V15 */"),
              "the header records both verdicts — got: " + trim(hdr));
#endif
    const std::string db = read_file(root + "/.build/compile_commands.json");
    CHECK_MSG(contains(db, "generated"),
              "the generated dir rides the compile DB — got: " + trim(db));

    // 3. THE CONSISTENCY LAW: machine-dependent verdicts (memfd_create is
    //    glibc-version-dependent, AVX2 needs -mavx2) — whatever the
    //    platform says, the header and the app AGREE. The record is honest;
    //    the value of the record is the platform's, not the fixture's.
    const bool memfd_on = contains(r1.out, "memfd:on");
    const bool avx2_on = contains(r1.out, "avx2:on");
    CHECK_MSG(contains(hdr, "#define HAVE_MEMFD_CREATE 1") == memfd_on,
              "the memfd verdict agrees between header and app");
    CHECK_MSG(contains(hdr, "#define HAVE_AVX2 1") == avx2_on,
              "the avx2 verdict agrees between header and app");

    // 4. THE PARSE DEATHS — the closed shape at the wire.
    const auto die = [&](const std::string& json) {
        write_file(root + "/vcpm.json", json);
        return run("cd '" + root + "' && '" + g_vcpm + "' build");
    };
    const auto d1 = die(R"JSON({
  "name": "bad", "std": "c++20",
  "probes": { "header": "vcpm_config.h", "checks": [
    { "define": "X", "hasHeader": "stdio.h", "frobnicate": 1 } ] },
  "targets": { "app": { "type": "app", "src": ["app.cpp"] } }
})JSON");
    CHECK_MSG(d1.code != 0 && contains(d1.out, "frobnicate"),
              "an unknown check member dies naming it — got: " + trim(d1.out));
    const auto d2 = die(R"JSON({
  "name": "bad", "std": "c++20",
  "probes": { "header": "vcpm_config.h", "checks": [
    { "define": "X", "hasHeader": "stdio.h", "compiles": "int x;" } ] },
  "targets": { "app": { "type": "app", "src": ["app.cpp"] } }
})JSON");
    CHECK_MSG(d2.code != 0 && contains(d2.out, "hasHeader") &&
                  contains(d2.out, "compiles"),
              "two probe kinds in one check die naming both — got: " +
                  trim(d2.out));
    const auto d3 = die(R"JSON({
  "name": "bad", "std": "c++20",
  "probes": { "header": "vcpm_config.h", "checks": [
    { "hasHeader": "stdio.h" } ] },
  "targets": { "app": { "type": "app", "src": ["app.cpp"] } }
})JSON");
    // NB: the pass must NOT be an accident of substring — the top-level
    // field list itself contains "defines", which contains "define".
    // Demand the death NAMES the check's missing member, not the list.
    CHECK_MSG(d3.code != 0 && contains(d3.out, "checks[0]") &&
                  !contains(d3.out, "unknown field \"probes\""),
              "a check without define dies naming checks[0] — got: " +
                  trim(d3.out));
    const auto d5 = die(R"JSON({
  "name": "bad", "std": "c++20",
  "probes": { "checks": [] },
  "targets": { "app": { "type": "app", "src": ["app.cpp"] } }
})JSON");
    CHECK_MSG(d5.code != 0 && contains(d5.out, "header"),
              "probes without a header name dies naming it — got: " +
                  trim(d5.out));
    const auto d6 = die(R"JSON({
  "name": "bad", "std": "c++20",
  "probes": { "header": "vcpm_config.h", "checks": [
    { "define": "X" } ] },
  "targets": { "app": { "type": "app", "src": ["app.cpp"] } }
})JSON");
    CHECK_MSG(d6.code != 0 && contains(d6.out, "kind"),
              "a check with no probe kind dies naming the rule — got: " +
                  trim(d6.out));
    const auto d4 = die(R"JSON({
  "name": "bad", "std": "c++20",
  "probes": { "header": "vcpm_config.h", "checks": { "define": "X" } },
  "targets": { "app": { "type": "app", "src": ["app.cpp"] } }
})JSON");
    CHECK_MSG(d4.code != 0 && contains(d4.out, "checks"),
              "a non-array checks dies — got: " + trim(d4.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 2. PKG-CONFIG EXPORT — the ecosystem contract on prefix install
// ---------------------------------------------------------------------------

static void test_pkgconfig_export() {
    const std::string root = "/tmp/vcpm-v15-pkgconfig";
    fs::remove_all(root);
    const std::string pfx = root + "/prefix";
    unsetenv("VCPM_TARGET");

    write_file(root + "/vcpm.json", R"JSON({
  "name": "widgetry",
  "version": "1.2.3",
  "std": "c++20",
  "targets": {
    "widget": {
      "type": "lib",
      "src": ["src/widget.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "widgetapp": { "type": "app", "src": ["src/app.cpp"], "deps": ["widget"] }
  },
  "install": { "targets": ["widget", "widgetapp"] }
})JSON");
    write_file(root + "/include/widget.h",
               "#pragma once\nint widget_answer();\n");
    write_file(root + "/src/widget.cpp",
               "#include <widget.h>\nint widget_answer() { return 42; }\n");
    write_file(root + "/src/app.cpp",
               "#include <cstdio>\n#include <widget.h>\n"
               "int main() { std::printf(\"answer:%d\\n\", widget_answer()); "
               "return 0; }\n");

    // 1. THE EXPORT: install --prefix emits the .pc for the lib, and ONLY
    //    for the lib — pkg-config is the library contract, not the app one.
    const auto inst = run("cd '" + root + "' && '" + g_vcpm +
                          "' install --prefix '" + pfx + "'");
    CHECK_MSG(inst.code == 0, "the prefix install succeeds — got: " + trim(inst.out));
    const std::string pc = read_file(pfx + "/lib/pkgconfig/widget.pc");
    CHECK_MSG(!pc.empty(), "widget.pc exists at <prefix>/lib/pkgconfig/");
    CHECK_MSG(contains(pc, "prefix=" + pfx + "\n"),
              "the .pc pins the absolute prefix — got: " + trim(pc));
    CHECK_MSG(contains(line_starting(pc, "Cflags:"),
                       "-I${prefix}/include/widget"),
              "Cflags points at the public-header namespace — got: " +
                  line_starting(pc, "Cflags:"));
    CHECK_MSG(contains(line_starting(pc, "Libs:"), "-L${prefix}/lib") &&
                  contains(line_starting(pc, "Libs:"), "-lwidget"),
              "Libs carries the link layer — got: " +
                  line_starting(pc, "Libs:"));
    // THE VERSION LAW: pkgconf 3.x skips a .pc with no `Version:` field, so
    // the export stamps the manifest's declared version — or the ecosystem
    // silently finds nothing. The version is the PROJECT's, from the
    // top-level "version" field (the spec's manifest example declares it).
    CHECK_MSG(contains(line_starting(pc, "Version:"), "1.2.3"),
               "the .pc stamps the declared version — got: " +
                   line_starting(pc, "Version:"));
    // No fabricated Requires: a dep-free lib exports no dependency claims.
    CHECK_MSG(line_starting(pc, "Requires:").empty(),
              "a dep-free lib fabricates no Requires — got: " + trim(pc));
    CHECK_MSG(!fs::exists(pfx + "/lib/pkgconfig/widgetapp.pc"),
              "the app exports no .pc — pkg-config is the library contract");

    // 2. THE RECEIPT LAW EXTENDS: every staged file is receipted, the .pc
    //    included (which is also why uninstall removal is free: the receipt
    //    drives it).
    const std::string receipt =
        read_file(pfx + "/share/widgetry/.vcpm-receipt.json");
    CHECK_MSG(contains(receipt, "lib/pkgconfig/widget.pc"),
              "the receipt lists the .pc — got: " + trim(receipt));

    // 3. THE PROOF (the spec's own): a downstream NON-vcpm consumer —
    //    raw g++, flags from pkg-config, no vcpm anywhere in the loop.
    const auto q1 = run("PKG_CONFIG_PATH='" + pfx +
                        "/lib/pkgconfig' pkg-config --cflags widget");
    CHECK_MSG(q1.code == 0 &&
                  contains(q1.out, "-I" + pfx + "/include/widget"),
              "pkg-config answers the Cflags — got: " + trim(q1.out));
    const auto q2 = run("PKG_CONFIG_PATH='" + pfx +
                        "/lib/pkgconfig' pkg-config --libs widget");
    CHECK_MSG(q2.code == 0 && contains(q2.out, "-L" + pfx + "/lib") &&
                  contains(q2.out, "-lwidget"),
              "pkg-config answers the Libs — got: " + trim(q2.out));
    // THE VERSION CHANNEL, end to end: pkg-config reads the stamp back.
    const auto q3 = run("PKG_CONFIG_PATH='" + pfx +
                        "/lib/pkgconfig' pkg-config --modversion widget");
    CHECK_MSG(q3.code == 0 && contains(q3.out, "1.2.3"),
               "pkg-config answers the version — got: " + trim(q3.out));
    write_file(root + "/consumer.cpp",
               "#include <cstdio>\n#include <widget.h>\n"
               "int main() { std::printf(\"answer:%d\\n\", widget_answer()); "
               "return 0; }\n");
    const auto cc = run("cd '" + root + "' && g++ -std=c++20 consumer.cpp "
                        "$(PKG_CONFIG_PATH='" + pfx +
                        "/lib/pkgconfig' pkg-config --cflags --libs widget) "
                        "-o consumer");
    CHECK_MSG(cc.code == 0, "the downstream consumer compiles+links — got: " +
                                trim(cc.out));
    const auto crun = run("'" + root + "/consumer'");
    CHECK_MSG(crun.code == 0 && contains(crun.out, "answer:42"),
              "the downstream consumer RUNS against the installed lib — got: " +
                  trim(crun.out));

    // 4. THE DRY-RUN LAW: announces the export, writes NOTHING.
    const std::string pfx2 = root + "/prefix-dry";
    const auto dry = run("cd '" + root + "' && '" + g_vcpm +
                         "' install --prefix '" + pfx2 + "' --dry-run");
    CHECK_MSG(dry.code == 0 && contains(dry.out, "lib/pkgconfig/widget.pc"),
              "the dry run announces the .pc — got: " + trim(dry.out));
    std::error_code ec;
    CHECK_MSG(!fs::exists(pfx2), "the dry run leaves no trace");

    // 5. THE FALLBACK LAW: a project that declares NO version still ships a
    //    valid .pc — pkgconf 3.x skips Version-less files, so the export
    //    stamps 0.0.0 (the semver convention for "no version yet"). The
    //    fallback is a law, not a nicety: a Version-less .pc is an invalid
    //    .pc, and an invalid .pc is invisible to the ecosystem.
    const std::string root2 = "/tmp/vcpm-v15-pkgconfig-noversion";
    fs::remove_all(root2);
    write_file(root2 + "/vcpm.json", R"JSON({
  "name": "noversionry",
  "targets": {
    "plain": { "type": "lib", "src": ["src/plain.cpp"] }
  },
  "install": { "targets": ["plain"] }
})JSON");
    write_file(root2 + "/src/plain.cpp",
               "int plain_answer();\nint plain_answer() { return 7; }\n");
    const std::string pfx_nover = root2 + "/prefix";
    const auto inst_nover = run("cd '" + root2 + "' && '" + g_vcpm +
                                "' install --prefix '" + pfx_nover + "'");
    CHECK_MSG(inst_nover.code == 0,
               "an undeclared-version project still installs — got: " +
                   trim(inst_nover.out));
    const std::string pc_nover =
        read_file(pfx_nover + "/lib/pkgconfig/plain.pc");
    CHECK_MSG(contains(line_starting(pc_nover, "Version:"), "0.0.0"),
               "the fallback stamps 0.0.0 — got: " +
                   line_starting(pc_nover, "Version:"));
    const auto q4 = run("PKG_CONFIG_PATH='" + pfx_nover +
                        "/lib/pkgconfig' pkg-config --modversion plain");
    CHECK_MSG(q4.code == 0 && contains(q4.out, "0.0.0"),
               "the fallback .pc is parseable by pkg-config — got: " +
                   trim(q4.out));
    fs::remove_all(root2);

    // 6. THE TYPE LAW: "version" is a string field like every other — a
    //    non-string dies at parse time, naming the field (the closed-schema
    //    law, one more field).
    write_file(root + "/bad-version.json", R"JSON({
  "name": "widgetry",
  "version": 42,
  "targets": {}
})JSON");
    const auto badver = run("'" + g_vcpm + "' validate '" +
                            root + "/bad-version.json'");
    CHECK_MSG(badver.code != 0,
               "a non-string version dies at parse time — got: " +
                   trim(badver.out));
    CHECK_MSG(contains(badver.out, "version"),
               "the diagnostic names the field — got: " + trim(badver.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 4. THE VENDOR SDK LOCATOR CHANNEL ("sdks")
// ---------------------------------------------------------------------------
//
// A top-level "sdks" block is a REGISTRY of vendor SDK locators; a target's
// "deps": { "<name>": "sdk" } is a REFERENCE — the dep name IS the sdks
// key, and the value "sdk" is the keyword selecting the channel. The
// independent block exists so when-instances can selectively bind a given
// SDK: the when-block deps fold makes that composition free (no new
// mechanism). CAMELCASE LAW repairs the spec example's snake_case locator
// keys at the wire: includeSubpath/libSubpath/libsPosix/libsWindows/
// pkgConfigFallback.
//
// Claims pinned here (each a failing test of its own):
//   1. END-TO-END: env var set -> the locator resolves: includeSubpath
//      rides the include path, libSubpath rides the link search path,
//      libsPosix becomes -l flags; the app compiles, links, RUNS.
//   2. HONEST DEATH: env unset -> resolution dies naming the variable
//      (resolution dies first — the law: before any artifact).
//   3. REFERENCE LAW: dep value "sdk" with no matching sdks key dies AT
//      PARSE TIME, naming the dep.
//   4. CLOSED SCHEMA: the locator object is closed like every other vcpm
//      object; unknown members die at parse naming the field.

static void test_sdks_locator_channel() {
    const std::string sdkroot = "/tmp/vcpm-v15-r3-fakesdk";
    const std::string root = "/tmp/vcpm-v15-r3-sdkproj";
    fs::remove_all(sdkroot);
    fs::remove_all(root);
    unsetenv("FAKESDK_ROOT"); // hermetic: the shell's env never leaks in

    // The fake vendor SDK: a C-ABI header + static archive, BUILT by the
    // fixture — a locator channel that cannot link a real .a proves
    // nothing. The interface is extern "C": unmangled symbols, so the
    // fixture's compiler choice (gcc, this box's ground truth) never meets
    // an ABI mismatch with the app's probed toolchain.
    write_file(sdkroot + "/include/fakesdk.h", R"H(
#ifndef FAKESDK_H
#define FAKESDK_H
#ifdef __cplusplus
extern "C" {
#endif
int fakesdk_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(sdkroot + "/fakesdk.c",
               "int fakesdk_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + sdkroot + "/lib' && gcc -O2 -c '" +
                        sdkroot + "/fakesdk.c' -o '" + sdkroot +
                        "/fakesdk.o' && ar rcs '" + sdkroot +
                        "/lib/libfakesdk.a' '" + sdkroot + "/fakesdk.o'");
    CHECK_MSG(ar.code == 0,
               "the fixture's fake SDK archive builds — got: " + trim(ar.out));

    write_file(root + "/vcpm.json", R"JSON({
  "name": "sdkry",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"]
    }
  },
  "targets": {
    "consumer": {
      "type": "app",
      "src": ["src/main.cpp"],
      "deps": { "fakesdk": "sdk" }
    }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <fakesdk.h>
#include <cstdio>
int main() {
    std::printf("fakesdk says %d\n", fakesdk_answer());
    return 0;
}
)CPP");

    // Claim 1 — THE END-TO-END LAW: env set, the locator resolves and the
    // app runs against the vendor SDK. The proof is the app's own output:
    // a header that resolves, an archive that links, a number that runs.
    setenv("FAKESDK_ROOT", sdkroot.c_str(), 1);
    const auto b1 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b1.code == 0, "the SDK build succeeds — got: " + trim(b1.out));
    const auto r1 = run("'" + root + "/.build/bin/consumer'");
    CHECK_MSG(r1.code == 0 && contains(r1.out, "fakesdk says 42"),
               "the app runs against the fake SDK — got: " + trim(r1.out));
    unsetenv("FAKESDK_ROOT");

    // Claim 2 — THE HONEST-DEATH LAW: env unset -> resolution dies naming
    // the variable. Resolution dies FIRST (the law): before any
    // artifact is written.
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b2.code != 0, "an unset SDK env var dies — got: " +
                                trim(b2.out));
    CHECK_MSG(contains(b2.out, "FAKESDK_ROOT"),
               "the death names the env var — got: " + trim(b2.out));

    // Claim 3 — THE REFERENCE LAW: dep value "sdk" with no matching sdks
    // key dies AT PARSE TIME, naming the dep. (No "sdks" block at all:
    // every "sdk" reference dangles.)
    write_file(root + "/orphan.json", R"JSON({
  "name": "orphanry",
  "targets": {
    "consumer": {
      "type": "app",
      "src": ["src/main.cpp"],
      "deps": { "nosuchsdk": "sdk" }
    }
  }
})JSON");
    const auto v3 =
        run("'" + g_vcpm + "' validate '" + root + "/orphan.json'");
    CHECK_MSG(v3.code != 0,
               "a dangling \"sdk\" reference dies at parse — got: " +
                   trim(v3.out));
    CHECK_MSG(contains(v3.out, "nosuchsdk"),
               "the death names the dep — got: " + trim(v3.out));

    // Claim 4 — THE CLOSED-SCHEMA LAW: the locator object is closed like
    // every other vcpm object; unknown members die at parse naming them.
    write_file(root + "/bogus.json", R"JSON({
  "name": "bogusry",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"],
      "bogusMember": "x"
    }
  },
  "targets": {}
})JSON");
    const auto v4 =
        run("'" + g_vcpm + "' validate '" + root + "/bogus.json'");
    CHECK_MSG(v4.code != 0,
               "an unknown locator member dies at parse — got: " +
                   trim(v4.out));
    CHECK_MSG(contains(v4.out, "bogusMember"),
               "the death names the member — got: " + trim(v4.out));

    fs::remove_all(sdkroot);
    fs::remove_all(root);
}

// THE CONFIG FEEDS THE SDK LANE — the resolved config supplies the
// SDK root. A config block declares the locator's env var; .vcpmrc answers
// it; the sdk locator reads the resolved value. The env var stays UNSET —
// the root rides .vcpmrc, not the environment. The end-to-end proof: the app
// builds and runs against the SDK whose root came from the config channel.
// (The build path resolves config NON-INTERACTIVELY — the 3-arg resolve
// never prompts, never blocks: CI-safe by construction.)
static void test_sdks_config_feeds_locator() {
    const std::string sdkroot = "/tmp/vcpm-v24r6-fakesdk";
    const std::string root = "/tmp/vcpm-v24r6-sdkproj";
    fs::remove_all(sdkroot);
    fs::remove_all(root);
    unsetenv("FAKESDK_ROOT"); // hermetic: the shell's env never leaks in

    // The fake vendor SDK: a C-ABI header + static archive, BUILT by the
    // fixture (the harness's own proof — a locator channel that cannot
    // link a real .a proves nothing).
    write_file(sdkroot + "/include/fakesdk.h", R"H(
#ifndef FAKESDK_H
#define FAKESDK_H
#ifdef __cplusplus
extern "C" {
#endif
int fakesdk_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(sdkroot + "/fakesdk.c",
               "int fakesdk_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + sdkroot + "/lib' && gcc -O2 -c '" +
                        sdkroot + "/fakesdk.c' -o '" + sdkroot +
                        "/fakesdk.o' && ar rcs '" + sdkroot +
                        "/lib/libfakesdk.a' '" + sdkroot + "/fakesdk.o'");
    CHECK_MSG(ar.code == 0,
              "the fixture's fake SDK archive builds — got: " + trim(ar.out));

    // The project: an sdk locator + a config block declaring its env var.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "sdkry",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"]
    }
  },
  "config": {
    "fakesdkRoot": {
      "env": "FAKESDK_ROOT",
      "prompt": "Path to fakesdk",
      "type": "path"
    }
  },
  "targets": {
    "consumer": {
      "type": "app",
      "src": ["src/main.cpp"],
      "deps": { "fakesdk": "sdk" }
    }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <fakesdk.h>
#include <cstdio>
int main() {
    std::printf("fakesdk says %d\n", fakesdk_answer());
    return 0;
}
)CPP");

    // .vcpmrc answers the config key — the env var stays UNSET. (Plain
    // string, not a raw-string nest: the delimiter soup produced malformed
    // JSON once, and a malformed rc starves the lane silently — honesty
    // costs a backslash.)
    write_file(root + "/.vcpmrc", "{\"fakesdkRoot\": \"" + sdkroot + "\"}");

    // The build resolves the sdk via the config (.vcpmrc), not the env.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the .vcpmrc-fed SDK build succeeds — got: " + trim(b.out));
    const auto r = run("'" + root + "/.build/bin/consumer'");
    CHECK_MSG(r.code == 0 && contains(r.out, "fakesdk says 42"),
              "the app runs against the config-fed SDK — got: " +
                  trim(r.out));

    fs::remove_all(sdkroot);
    fs::remove_all(root);
}

// 5. PER-TARGET SDK SELECTIVITY — SDK selectivity wants PER-TARGET
// resolution, NOT the global ext_deps bake.
// A target declaring "deps": {"<name>": "sdk"} gets -I/-L/-l on ITS OWN edges;
// a target declaring no SDK deps rides none. The oracle is the generated
// build.ninja itself: the binding target's compile edge carries the SDK
// include and its link edge carries -L/-l; the non-binding target's edges
// carry NOTHING of the vendor world. Both apps still run (the binding one
// against the SDK, the plain one clean) — selectivity is not sabotage.
static void test_sdks_per_target_selectivity() {
    const std::string sdkroot = "/tmp/vcpm-v15-r4-fakesdk";
    const std::string root = "/tmp/vcpm-v15-r4-sdkproj";
    fs::remove_all(sdkroot);
    fs::remove_all(root);
    unsetenv("FAKESDK_ROOT"); // hermetic: the shell's env never leaks in

    // The fake vendor SDK: the same fabricated oracle as the locator
    // channel — a C-ABI header + static archive, BUILT by the fixture (a
    // locator channel that cannot link a real .a proves nothing).
    write_file(sdkroot + "/include/fakesdk.h", R"H(
#ifndef FAKESDK_H
#define FAKESDK_H
#ifdef __cplusplus
extern "C" {
#endif
int fakesdk_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(sdkroot + "/fakesdk.c",
               "int fakesdk_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + sdkroot + "/lib' && gcc -O2 -c '" +
                        sdkroot + "/fakesdk.c' -o '" + sdkroot +
                        "/fakesdk.o' && ar rcs '" + sdkroot +
                        "/lib/libfakesdk.a' '" + sdkroot + "/fakesdk.o'");
    CHECK_MSG(ar.code == 0,
               "the fixture's fake SDK archive builds — got: " + trim(ar.out));

    // Two apps, one SDK: bound declares it, plain declares nothing.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "sdkselect",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"]
    }
  },
  "targets": {
    "bound": {
      "type": "app",
      "src": ["src/bound.cpp"],
      "deps": { "fakesdk": "sdk" }
    },
    "plain": {
      "type": "app",
      "src": ["src/plain.cpp"]
    }
  }
})JSON");
    write_file(root + "/src/bound.cpp", R"CPP(#include <fakesdk.h>
#include <cstdio>
int main() {
    std::printf("fakesdk says %d\n", fakesdk_answer());
    return 0;
}
)CPP");
    write_file(root + "/src/plain.cpp", R"CPP(#include <cstdio>
int main() {
    std::printf("plain ok\n");
    return 0;
}
)CPP");

    setenv("FAKESDK_ROOT", sdkroot.c_str(), 1);
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
               "the two-app SDK build succeeds — got: " + trim(b.out));
    const auto rb = run("'" + root + "/.build/bin/bound'");
    CHECK_MSG(rb.code == 0 && contains(rb.out, "fakesdk says 42"),
               "the binding app runs against the fake SDK — got: " +
                   trim(rb.out));
    const auto rp = run("'" + root + "/.build/bin/plain'");
    CHECK_MSG(rp.code == 0 && contains(rp.out, "plain ok"),
               "the non-binding app runs clean — got: " + trim(rp.out));

    // THE SELECTIVITY ORACLE: the generated build.ninja, block by block.
    // A block = a "build ..." line plus its indented variable lines.
    std::ifstream in(root + "/.build/build.ninja");
    const std::string ninja_text((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
    std::vector<std::string> blocks;
    size_t pos = 0;
    while (pos < ninja_text.size()) {
        size_t nl = ninja_text.find('\n', pos);
        if (nl == std::string::npos) nl = ninja_text.size();
        const std::string line = ninja_text.substr(pos, nl - pos);
        if (line.rfind("build ", 0) == 0)
            blocks.push_back(line);
        else if (!blocks.empty() && !line.empty() && line[0] == ' ')
            blocks.back() += "\n" + line;
        pos = nl + 1;
    }
    const auto find_block = [&](const std::string& needle) {
        for (const auto& blk : blocks)
            if (blk.find(needle) != std::string::npos) return blk;
        return std::string();
    };
    const std::string bound_obj = find_block(": cxx src/bound.cpp");
    const std::string plain_obj = find_block(": cxx src/plain.cpp");
    const std::string bound_link = find_block("bin/bound: link");
    const std::string plain_link = find_block("bin/plain: link");
    CHECK_MSG(!bound_obj.empty() && !plain_obj.empty() &&
                  !bound_link.empty() && !plain_link.empty(),
               "the build graph carries all four edges — got: " + ninja_text);
    CHECK_MSG(bound_obj.find("-I" + sdkroot + "/include") != std::string::npos,
               "the binding target's compile edge carries the SDK include — "
               "got: " +
                   bound_obj);
    CHECK_MSG(plain_obj.find(sdkroot) == std::string::npos,
               "the non-binding target's compile edge sees NO vendor path — "
               "got: " +
                   plain_obj);
    CHECK_MSG(bound_link.find("-L" + sdkroot + "/lib") != std::string::npos &&
                  bound_link.find("-lfakesdk") != std::string::npos,
               "the binding target's link edge carries -L and -l — got: " +
                   bound_link);
    CHECK_MSG(plain_link.find(sdkroot) == std::string::npos &&
                  plain_link.find("fakesdk") == std::string::npos,
               "the non-binding target's link edge sees NO vendor lib — got: " +
                   plain_link);

    fs::remove_all(sdkroot);
    fs::remove_all(root);
}

// 6. WHEN-BLOCK SDK BINDING PROOF + THE INSTALL CONSUMPTION LAW.
// The stated purpose for the independent "sdks" block: when-
// instances selectively bind a given SDK. The association channel exists
// (merge_when_blocks records sdk-kind deps onto the OWNING target); this
// test PROVES it end to end: a matching block (the host's own os word,
// uname's answer) binds the SDK on its target's edges; a non-matching
// block (os:["windows"]) binds NOTHING. Same build.ninja block oracle as
// the selectivity suite.
// SECOND CLAIM — THE INSTALL CONSUMPTION LAW (the channel-independence
// law, on every entry point): `vcpm install` on an SDK project must NEVER
// touch vcpkg — the vendor channel is not vcpkg's jurisdiction. Oracle: a
// fake vcpkg shim on PATH that RECORDS its invocation and exits 1 (a shim
// that fabricates is a lie; a shim that records is the truth). Install must
// succeed and the record file must NOT exist.
static void test_sdks_when_block_binding() {
    const std::string sdkroot = "/tmp/vcpm-v15-r5-fakesdk";
    const std::string root = "/tmp/vcpm-v15-r5-sdkproj";
    const std::string bindir = "/tmp/vcpm-v15-r5-fakevcpkg";
    const std::string record = "/tmp/vcpm-v15-r5-vcpkg-record.txt";
    fs::remove_all(sdkroot);
    fs::remove_all(root);
    fs::remove_all(bindir);
    fs::remove(record);
    unsetenv("FAKESDK_ROOT"); // hermetic: the shell's env never leaks in

    // The fake vendor SDK: the same fabricated oracle as the earlier suites.
    write_file(sdkroot + "/include/fakesdk.h", R"H(
#ifndef FAKESDK_H
#define FAKESDK_H
#ifdef __cplusplus
extern "C" {
#endif
int fakesdk_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(sdkroot + "/fakesdk.c",
               "int fakesdk_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + sdkroot + "/lib' && gcc -O2 -c '" +
                        sdkroot + "/fakesdk.c' -o '" + sdkroot +
                        "/fakesdk.o' && ar rcs '" + sdkroot +
                        "/lib/libfakesdk.a' '" + sdkroot + "/fakesdk.o'");
    CHECK_MSG(ar.code == 0,
               "the fixture's fake SDK archive builds — got: " + trim(ar.out));

    // Two targets, one SDK, opposite platform blocks: linux binds, windows
    // never does (this box's own words say so).
    // The linbound block rides the HOST's own os word (uname's answer —
    // vcpm's predicate axis); the winbound block never matches either box.
    write_file(root + "/vcpm.json",
               std::string(R"JSON({
  "name": "sdkwhen",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"]
    }
  },
  "targets": {
    "linbound": {
      "type": "app",
      "src": ["src/linbound.cpp"],
      "when": [
        { "os": [")JSON") + harness::host_os_word() +
               R"JSON("], "deps": { "fakesdk": "sdk" } }
      ]
    },
    "winbound": {
      "type": "app",
      "src": ["src/winbound.cpp"],
      "when": [
        { "os": ["windows"], "deps": { "fakesdk": "sdk" } }
      ]
    }
  }
})JSON");
    write_file(root + "/src/linbound.cpp", R"CPP(#include <fakesdk.h>
#include <cstdio>
int main() {
    std::printf("fakesdk says %d\n", fakesdk_answer());
    return 0;
}
)CPP");
    write_file(root + "/src/winbound.cpp", R"CPP(#include <cstdio>
int main() {
    std::printf("windows block never bound\n");
    return 0;
}
)CPP");

    setenv("FAKESDK_ROOT", sdkroot.c_str(), 1);
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
               "the two-target when-block SDK build succeeds — got: " +
                   trim(b.out));
    const auto rl = run("'" + root + "/.build/bin/linbound'");
    CHECK_MSG(rl.code == 0 && contains(rl.out, "fakesdk says 42"),
               "the matching block's target runs against the fake SDK — got: " +
                   trim(rl.out));
    const auto rw = run("'" + root + "/.build/bin/winbound'");
    CHECK_MSG(rw.code == 0 && contains(rw.out, "windows block never bound"),
               "the non-matching block's target runs clean — got: " +
                   trim(rw.out));

    // THE SELECTIVITY ORACLE: the generated build.ninja, block by block.
    std::ifstream in(root + "/.build/build.ninja");
    const std::string ninja_text((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
    std::vector<std::string> blocks;
    size_t pos = 0;
    while (pos < ninja_text.size()) {
        size_t nl = ninja_text.find('\n', pos);
        if (nl == std::string::npos) nl = ninja_text.size();
        const std::string line = ninja_text.substr(pos, nl - pos);
        if (line.rfind("build ", 0) == 0)
            blocks.push_back(line);
        else if (!blocks.empty() && !line.empty() && line[0] == ' ')
            blocks.back() += "\n" + line;
        pos = nl + 1;
    }
    const auto find_block = [&](const std::string& needle) {
        for (const auto& blk : blocks)
            if (blk.find(needle) != std::string::npos) return blk;
        return std::string();
    };
    const std::string lin_obj = find_block(": cxx src/linbound.cpp");
    const std::string win_obj = find_block(": cxx src/winbound.cpp");
    const std::string lin_link = find_block("bin/linbound: link");
    const std::string win_link = find_block("bin/winbound: link");
    CHECK_MSG(!lin_obj.empty() && !win_obj.empty() && !lin_link.empty() &&
                  !win_link.empty(),
               "the build graph carries all four edges — got: " + ninja_text);
    CHECK_MSG(lin_obj.find("-I" + sdkroot + "/include") != std::string::npos,
               "the matching block's target carries the SDK include — got: " +
                   lin_obj);
    CHECK_MSG(win_obj.find(sdkroot) == std::string::npos,
               "the non-matching block's target sees NO vendor path — got: " +
                   win_obj);
    CHECK_MSG(lin_link.find("-L" + sdkroot + "/lib") != std::string::npos &&
                  lin_link.find("-lfakesdk") != std::string::npos,
               "the matching block's link edge carries -L and -l — got: " +
                   lin_link);
    CHECK_MSG(win_link.find(sdkroot) == std::string::npos &&
                  win_link.find("fakesdk") == std::string::npos,
               "the non-matching block's link edge sees NO vendor lib — got: " +
                   win_link);

    // THE INSTALL CONSUMPTION LAW: the recording fake vcpkg must NEVER be
    // invoked — the SDK channel is not vcpkg's jurisdiction, on every entry
    // point (the channel-independence law, extended to install).
    write_file(bindir + "/vcpkg",
               "#!/bin/sh\necho \"$@\" >> '" + record + "'\nexit 1\n");
    const auto chmod = run("chmod +x '" + bindir + "/vcpkg'");
    CHECK_MSG(chmod.code == 0,
               "the fake vcpkg shim is executable — got: " + trim(chmod.out));
    const auto inst = run("cd '" + root + "' && PATH=\"" + bindir +
                          ":$PATH\" '" + g_vcpm + "' install");
    CHECK_MSG(inst.code == 0,
               "install on an SDK project succeeds WITHOUT vcpkg — got: " +
                   trim(inst.out));
    CHECK_MSG(!fs::exists(record),
               "vcpkg was NEVER invoked for an SDK project — record: " +
                   (fs::exists(record) ? trim(run("cat '" + record +
                                                  "'").out)
                                       : std::string("<absent>")));

    fs::remove_all(sdkroot);
    fs::remove_all(root);
    fs::remove_all(bindir);
    fs::remove(record);
}

// 7. THE TYPE-LAW PINS. The sdk-locator type deaths, pinned by
// test: env/libsPosix must be arrays of NON-EMPTY strings;
// includeSubpath/libSubpath must be NON-EMPTY strings. A pinning test is
// still a test: it demands the death NAMING the field. The positive control
// proves the deaths are SPECIFIC, not a blanket rejection (an oracle that
// passes for the wrong reason is a lying oracle).
static void test_sdks_type_laws() {
    const std::string root = "/tmp/vcpm-v15-r6-types";
    fs::remove_all(root);

    const auto dies = [&](const std::string& json, const std::string& field,
                          const std::string& claim) {
        write_file(root + "/case.json", json);
        const auto v = run("'" + g_vcpm + "' validate '" + root +
                           "/case.json'");
        CHECK_MSG(v.code != 0, claim + " — got: " + trim(v.out));
        CHECK_MSG(contains(v.out, field),
                  claim + " names \"" + field + "\" — got: " + trim(v.out));
    };

    dies(R"JSON({
  "name": "typeenv",
  "sdks": { "fakesdk": { "env": "FAKESDK_ROOT" } }
})JSON",
         "env", "a non-array env dies");
    dies(R"JSON({
  "name": "typeenv0",
  "sdks": { "fakesdk": { "env": [""] } }
})JSON",
         "env", "an empty env element dies");
    dies(R"JSON({
  "name": "typeinc",
  "sdks": { "fakesdk": { "includeSubpath": "" } }
})JSON",
         "includeSubpath", "an empty includeSubpath dies");
    dies(R"JSON({
  "name": "typelib",
  "sdks": { "fakesdk": { "libSubpath": "" } }
})JSON",
         "libSubpath", "an empty libSubpath dies");
    dies(R"JSON({
  "name": "typelibs",
  "sdks": { "fakesdk": { "libsPosix": "fakesdk" } }
})JSON",
         "libsPosix", "a non-array libsPosix dies");

    // THE POSITIVE CONTROL: the valid locator passes — the deaths above are
    // specific, not a blanket rejection of the block.
    write_file(root + "/good.json", R"JSON({
  "name": "typegood",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"]
    }
  },
  "targets": {}
})JSON");
    const auto vg =
        run("'" + g_vcpm + "' validate '" + root + "/good.json'");
    CHECK_MSG(vg.code == 0, "the valid locator passes — got: " + trim(vg.out));

    fs::remove_all(root);
}

// 8. THE PKG-CONFIG FALLBACK — the wire is a STRING — the pkg-config package
// name; explicit provenance: the vendor's .pc name may differ from our
// locator key. THE FALLBACK LAW: the env list
// finds no root → `pkg-config --cflags/--libs <name>` supplies the flags
// instead (the law's own channel: flags from pkg-config, never filename
// archaeology). Unprobeable (pkg-config absent) or unsatisfiable (query
// fails) → honest DEATH naming the package — a silent no-flag degrade is a
// ninja mystery, and mysteries die at build time, not parse time. The .pc
// is fabricated RELOCATABLE (${prefix} unexpanded): pkg-config
// expands at query time.
static void test_sdks_pkg_config_fallback() {
    const std::string sdkroot = "/tmp/vcpm-v15-r7-fakesdk";
    const std::string pcdir = "/tmp/vcpm-v15-r7-pc";
    const std::string root = "/tmp/vcpm-v15-r7-proj";
    fs::remove_all(sdkroot);
    fs::remove_all(pcdir);
    fs::remove_all(root);
    unsetenv("FAKESDK_ROOT");   // hermetic: the shell's env never leaks in
    unsetenv("PKG_CONFIG_PATH"); // ditto: the fallback must EARN its path

    // The fake vendor SDK: header + archive (the earlier suites' oracle).
    write_file(sdkroot + "/include/fakesdk.h", R"H(
#ifndef FAKESDK_H
#define FAKESDK_H
#ifdef __cplusplus
extern "C" {
#endif
int fakesdk_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(sdkroot + "/fakesdk.c",
               "int fakesdk_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + sdkroot + "/lib' && gcc -O2 -c '" +
                        sdkroot + "/fakesdk.c' -o '" + sdkroot +
                        "/fakesdk.o' && ar rcs '" + sdkroot +
                        "/lib/libfakesdk.a' '" + sdkroot + "/fakesdk.o'");
    CHECK_MSG(ar.code == 0,
               "the fixture's fake SDK archive builds — got: " + trim(ar.out));
    // The fabricated .pc: relocatable (${prefix} unexpanded), Version:-stamped
    // (pkgconf 3.x SKIPS a Version-less .pc).
    write_file(pcdir + "/fakesdk.pc",
               "prefix=" + sdkroot + "\n"
               "Name: fakesdk\n"
               "Description: fake vendor SDK (fixture)\n"
               "Version: 1.0.0\n"
               "Cflags: -I${prefix}/include\n"
               "Libs: -L${prefix}/lib -lfakesdk\n");

    write_file(root + "/vcpm.json", R"JSON({
  "name": "sdkpc",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"],
      "pkgConfigFallback": "fakesdk"
    }
  },
  "targets": {
    "consumer": {
      "type": "app",
      "src": ["src/main.cpp"],
      "deps": { "fakesdk": "sdk" }
    }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <fakesdk.h>
#include <cstdio>
int main() {
    std::printf("fakesdk says %d\n", fakesdk_answer());
    return 0;
}
)CPP");

    // THE FALLBACK LAW: env UNSET, PKG_CONFIG_PATH earned → the .pc supplies
    // the flags and the app runs against the SDK.
    setenv("PKG_CONFIG_PATH", pcdir.c_str(), 1);
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
               "the pkg-config fallback resolves the SDK — got: " + trim(b.out));
    const auto r = run("'" + root + "/.build/bin/consumer'");
    CHECK_MSG(r.code == 0 && contains(r.out, "fakesdk says 42"),
               "the fallback-built app runs against the fake SDK — got: " +
                   trim(r.out));

    // THE HONEST-DEATH LAW: env unset AND no .pc anywhere → death naming the
    // package and the channel — never a silent no-flag build.
    unsetenv("PKG_CONFIG_PATH");
    const auto d = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(d.code != 0, "a dead fallback dies — got: " + trim(d.out));
    CHECK_MSG(contains(d.out, "pkg-config"),
               "the death names the channel — got: " + trim(d.out));

    // THE TYPE LAWS: the member is a closed-shape citizen — non-string and
    // empty die at parse naming the member; the valid string parses (the
    // positive control: the block is not blanket-rejected).
    const auto dies = [&](const std::string& value_json,
                          const std::string& claim) {
        write_file(root + "/case.json", R"JSON({
  "name": "sdkpctype",
  "sdks": {
    "fakesdk": { "pkgConfigFallback": )JSON" + value_json + R"JSON( }
  },
  "targets": {}
})JSON");
        const auto v = run("'" + g_vcpm + "' validate '" + root +
                           "/case.json'");
        CHECK_MSG(v.code != 0, claim + " — got: " + trim(v.out));
        CHECK_MSG(contains(v.out, "pkgConfigFallback"),
                  claim + " names the member — got: " + trim(v.out));
    };
    dies("42", "a non-string pkgConfigFallback dies");
    dies("\"\"", "an empty pkgConfigFallback dies");
    write_file(root + "/good.json", R"JSON({
  "name": "sdkpcgood",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "pkgConfigFallback": "fakesdk"
    }
  },
  "targets": {}
})JSON");
    const auto vg =
        run("'" + g_vcpm + "' validate '" + root + "/good.json'");
    CHECK_MSG(vg.code == 0, "the valid fallback member parses — got: " +
                                trim(vg.out));

    fs::remove_all(sdkroot);
    fs::remove_all(pcdir);
    fs::remove_all(root);
}

// 9. THE OS-SELECTION LAW — (the drawn member earns its name here:
// libsWindows). The platform's OWN words select the lib pair: a windows
// identity (uname lowered, or the axis profile when the axis is live) takes
// libs_windows; every other identity takes libs_posix. Absent pair = no
// flags (honest, the empty-member law). The oracle: the generated build.ninja
// — native carries -lfakesdk and NEVER sees sdkwin; a windows-identity axis
// carries -lsdkwin and NEVER sees -lfakesdk. The axis link DEATH is expected
// (no sdkwin archive exists on this box) — the written graph is the proof.
static void test_sdks_libs_windows() {
    const std::string sdkroot = "/tmp/vcpm-v15-r8-fakesdk";
    const std::string root = "/tmp/vcpm-v15-r8-sdkproj";
    fs::remove_all(sdkroot);
    fs::remove_all(root);
    unsetenv("FAKESDK_ROOT"); // hermetic: the shell's env never leaks in

    // The fake vendor SDK: header + archive (the family oracle).
    write_file(sdkroot + "/include/fakesdk.h", R"H(
#ifndef FAKESDK_H
#define FAKESDK_H
#ifdef __cplusplus
extern "C" {
#endif
int fakesdk_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(sdkroot + "/fakesdk.c",
               "int fakesdk_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + sdkroot + "/lib' && gcc -O2 -c '" +
                        sdkroot + "/fakesdk.c' -o '" + sdkroot +
                        "/fakesdk.o' && ar rcs '" + sdkroot +
                        "/lib/libfakesdk.a' '" + sdkroot + "/fakesdk.o'");
    CHECK_MSG(ar.code == 0,
               "the fixture's fake SDK archive builds — got: " + trim(ar.out));

    // Both pairs declared: posix for the host, windows for the axis.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "sdkpair",
  "sdks": {
    "fakesdk": {
      "env": ["FAKESDK_ROOT"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["fakesdk"],
      "libsWindows": ["sdkwin"]
    }
  },
  "targets": {
    "consumer": {
      "type": "app",
      "src": ["src/main.cpp"],
      "deps": { "fakesdk": "sdk" }
    }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <fakesdk.h>
#include <cstdio>
int main() {
    std::printf("fakesdk says %d\n", fakesdk_answer());
    return 0;
}
)CPP");
    // A windows-identity profile: the axis's OWN words, not the host's.
    write_file(root + "/winprofile.json", R"JSON({
  "triple": "x86_64-w64-mingw32",
  "os": "windows",
  "arch": "x86_64",
  "cc": "gcc",
  "cxx": "g++",
  "ar": "ar"
})JSON");

    const auto read_file = [](const std::string& path) {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
    };

    setenv("FAKESDK_ROOT", sdkroot.c_str(), 1);
    // NATIVE: the host's own words (linux) select the posix pair.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
               "the native SDK build succeeds — got: " + trim(b.out));
    const auto r = run("'" + root + "/.build/bin/consumer'");
    CHECK_MSG(r.code == 0 && contains(r.out, "fakesdk says 42"),
               "the native app runs against the fake SDK — got: " +
                   trim(r.out));
    const std::string native = read_file(root + "/.build/build.ninja");
    CHECK_MSG(contains(native, "-lfakesdk"),
               "the native link edge carries the posix lib — got: " + native);
    CHECK_MSG(!contains(native, "sdkwin"),
               "the native edge never sees the windows lib — got: " + native);

    // AXIS: the profile's own words (windows) select the windows pair. The
    // link dies (no sdkwin archive exists) — the WRITTEN graph is the oracle.
    const auto bx = run("cd '" + root + "' && '" + g_vcpm +
                        "' build --target '" + root + "/winprofile.json'");
    const std::string axis =
        read_file(root + "/.build/x86_64-w64-mingw32/build.ninja");
    CHECK_MSG(!axis.empty(),
               "the axis build graph is written (link death expected) — got: " +
                   trim(bx.out));
    CHECK_MSG(contains(axis, "-lsdkwin"),
               "the axis link edge carries the windows lib — got: " + axis);
    CHECK_MSG(!contains(axis, "-lfakesdk"),
               "the axis edge never sees the posix lib — got: " + axis);

    // THE TYPE LAWS: closed shape — non-array and empty elements die naming
    // the member; the positive control proves specificity.
    const auto dies = [&](const std::string& value_json,
                          const std::string& claim) {
        write_file(root + "/case.json", R"JSON({
  "name": "sdkwintype",
  "sdks": {
    "fakesdk": { "libsWindows": )JSON" + value_json + R"JSON( }
  },
  "targets": {}
})JSON");
        const auto v = run("'" + g_vcpm + "' validate '" + root +
                           "/case.json'");
        CHECK_MSG(v.code != 0, claim + " — got: " + trim(v.out));
        CHECK_MSG(contains(v.out, "libsWindows"),
                  claim + " names the member — got: " + trim(v.out));
    };
    dies("\"sdkwin\"", "a non-array libsWindows dies");
    dies("[\"\"]", "an empty libsWindows element dies");
    write_file(root + "/good.json", R"JSON({
  "name": "sdkwingood",
  "sdks": {
    "fakesdk": { "libsPosix": ["fakesdk"], "libsWindows": ["sdkwin"] }
  },
  "targets": {}
})JSON");
    const auto vg =
        run("'" + g_vcpm + "' validate '" + root + "/good.json'");
    CHECK_MSG(vg.code == 0, "the valid dual-pair locator parses — got: " +
                                trim(vg.out));

    fs::remove_all(sdkroot);
    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom, test_install.cpp:559).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_configure_probes();
    test_pkgconfig_export();
    test_sdks_locator_channel();
    test_sdks_config_feeds_locator();
    test_sdks_per_target_selectivity();
    test_sdks_when_block_binding();
    test_sdks_type_laws();
    test_sdks_pkg_config_fallback();
    test_sdks_libs_windows();
    return harness::summary("test_library_interop");
}