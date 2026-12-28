// tests/test_distro_packaging.cpp — source-distro & sandboxed
// packaging. The laws pinned here, each a claim the implementation must
// honor:
//   1. THE SYSTEM-DEPS LANE (--system-deps): the distro's own
//      channel — bypass vcpkg's world COMPLETELY: no triplet scan, no
//      .dependencies/ demand, no PKG_CONFIG_PATH override. Every string-spec
//      dep resolves against the HOST's pkg-config (the PKG_CONFIG env var
//      names the binary — the packager cross-sysroot law; its absence falls
//      back to PATH's pkg-config) or dies naming the dep (fail fast, the
//      spec's clear missing-library diagnostic). Without the flag the SAME
//      environment dies the vcpkg-channel death (the channel switch is the
//      flag's, not the environment's). The libs-form is the vcpkg channel's
//      (triplet layout synthesis): under --system-deps it dies naming the
//      member — a silent ignore is a lie.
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
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    // pclose RETURNS the wait status — passing it to waitpid as a pid is
    // the ECHILD trap that reads every SUCCESS as code -1 (learned the hard
    // way: the fixture's own oracle was lying).
    int st = pclose(p);
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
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

// ---------------------------------------------------------------------------
// 1. THE SYSTEM-DEPS LANE
// ---------------------------------------------------------------------------

static void test_system_deps() {
    const std::string root = "/tmp/vcpm-v16-r1-proj";
    const std::string pcdir = "/tmp/vcpm-v16-r1-pc";
    const std::string bindir = "/tmp/vcpm-v16-r1-bin";
    const std::string record = "/tmp/vcpm-v16-r1-vcpkg-record.txt";
    const std::string pcrecord = "/tmp/vcpm-v16-r1-pc-record.txt";
    fs::remove_all(root);
    fs::remove_all(pcdir);
    fs::remove_all(bindir);
    fs::remove(record);
    fs::remove(pcrecord);

    // The fabricated HOST lib: C-ABI header + static archive (the family
    // oracle — a channel that cannot link a real .a proves nothing), plus a
    // system-style .pc (relocatable ${prefix}, Version:-stamped: the
    // established law).
    write_file(root + "/host/include/fakelib.h", R"H(
#ifndef FAKELIB_H
#define FAKELIB_H
#ifdef __cplusplus
extern "C" {
#endif
int fakelib_answer(void);
#ifdef __cplusplus
}
#endif
#endif
)H");
    write_file(root + "/host/fakelib.c",
               "int fakelib_answer(void) { return 42; }\n");
    const auto ar = run("mkdir -p '" + root + "/host/lib' && gcc -O2 -c '" +
                        root + "/host/fakelib.c' -o '" + root +
                        "/host/fakelib.o' && ar rcs '" + root +
                        "/host/lib/libfakelib.a' '" + root + "/host/fakelib.o'");
    CHECK_MSG(ar.code == 0,
               "the fixture's host lib archive builds — got: " + trim(ar.out));
    write_file(pcdir + "/fakelib.pc",
               "prefix=" + root + "/host\n"
               "Name: fakelib\n"
               "Description: fixture host lib (distro mode)\n"
               "Version: 1.0.0\n"
               "Cflags: -I${prefix}/include\n"
               "Libs: -L${prefix}/lib -lfakelib\n");

    write_file(root + "/vcpm.json", R"JSON({
  "name": "distro1",
  "deps": { "fakelib": "*" },
  "targets": {
    "consumer": {
      "type": "app",
      "src": ["src/main.cpp"]
    }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <fakelib.h>
#include <cstdio>
int main() {
    std::printf("fakelib says %d\n", fakelib_answer());
    return 0;
}
)CPP");

    // THE ORACLE'S SANITY: a RECORDING vcpkg shim shadows the real one at
    // the head of PATH — any invocation writes the record and dies. This
    // box PROBED: /usr/bin/vcpkg EXISTS, so a "stripped PATH" is folklore;
    // the recording shim is the honest oracle (the law: a fabricating shim
    // is a lie, a recording shim is the truth).
    write_file(bindir + "/vcpkg",
               "#!/bin/sh\necho \"$@\" >> '" + record + "'\nexit 1\n");
    const auto chmodv = run("chmod +x '" + bindir + "/vcpkg'");
    CHECK_MSG(chmodv.code == 0,
               "the recording vcpkg shim is executable — got: " +
                   trim(chmodv.out));

    const std::string env =
        "PATH=\"" + bindir + ":$PATH\" PKG_CONFIG_PATH='" + pcdir + "' ";

    // THE LANE: env set, PKG_CONFIG_PATH earned, vcpkg absent → the host
    // pkg-config resolves the dep and the app RUNS against it.
    const auto b =
        run("cd '" + root + "' && " + env + "'" + g_vcpm + "' build --system-deps");
    CHECK_MSG(b.code == 0,
               "--system-deps resolves against host pkg-config — got: " +
                   trim(b.out));
    CHECK_MSG(!fs::exists(record),
               "vcpkg was NEVER invoked under --system-deps — got: " +
                   (fs::exists(record)
                        ? trim(run("cat '" + record + "'").out)
                        : std::string("<absent>")));
    const auto r = run("'" + root + "/.build/bin/consumer'");
    CHECK_MSG(r.code == 0 && contains(r.out, "fakelib says 42"),
               "the system-deps-built app runs against the host lib — got: " +
                   trim(r.out));

    // THE CHANNEL SWITCH: the SAME environment WITHOUT the flag dies the
    // vcpkg-channel death — the switch is the flag's, not the environment's.
    const auto d = run("cd '" + root + "' && " + env + "'" + g_vcpm + "' build");
    CHECK_MSG(d.code != 0, "without the flag the vcpkg channel dies — got: " +
                               trim(d.out));
    CHECK_MSG(contains(d.out, "install"),
               "the flag-less death names the vcpkg channel — got: " +
                   trim(d.out));

    // FAIL FAST: a dep with no system .pc dies naming the dep.
    write_file(root + "/nosuch.json", R"JSON({
  "name": "distro2",
  "deps": { "nosuchpc": "*" },
  "targets": {
    "consumer": { "type": "app", "src": ["src/main.cpp"] }
  }
})JSON");
    const auto m = run("cd '" + root + "' && " + env + "'" + g_vcpm +
                       "' build --system-deps nosuch.json");
    CHECK_MSG(m.code != 0, "an absent system .pc dies — got: " + trim(m.out));
    CHECK_MSG(contains(m.out, "nosuchpc"),
               "the death names the dep — got: " + trim(m.out));

    // THE LIBS-FORM LAW: the libs form is the vcpkg channel's (triplet
    // layout synthesis); under --system-deps it dies naming the member —
    // a silent ignore is a lie.
    write_file(root + "/libsform.json", R"JSON({
  "name": "distro3",
  "deps": { "fakelib": { "libs": ["fakelib"] } },
  "targets": {
    "consumer": { "type": "app", "src": ["src/main.cpp"] }
  }
})JSON");
    const auto lf = run("cd '" + root + "' && " + env + "'" + g_vcpm +
                        "' build --system-deps libsform.json");
    CHECK_MSG(lf.code != 0, "the libs-form dies under --system-deps — got: " +
                                trim(lf.out));
    CHECK_MSG(contains(lf.out, "libs-form"),
               "the death names the member — got: " + trim(lf.out));

    // THE PKG_CONFIG ENV LAW: the packager's cross-sysroot binary is HONORED
    // — a recording wrapper proves the env var, not PATH, decided.
    write_file(bindir + "/my-pc",
               "#!/bin/sh\necho \"$@\" >> '" + pcrecord + "'\n"
               "exec pkg-config \"$@\"\n");
    const auto chmod = run("chmod +x '" + bindir + "/my-pc'");
    CHECK_MSG(chmod.code == 0,
               "the recording pkg-config wrapper is executable — got: " +
                   trim(chmod.out));
    const auto pc = run("cd '" + root + "' && " + env + " PKG_CONFIG='" +
                        bindir + "/my-pc' '" + g_vcpm +
                        "' build --system-deps");
    CHECK_MSG(pc.code == 0 && fs::exists(pcrecord),
               "the PKG_CONFIG env var is honored — got: " + trim(pc.out));

    fs::remove_all(root);
    fs::remove_all(pcdir);
    fs::remove_all(bindir);
    fs::remove(record);
    fs::remove(pcrecord);
}

// ---------------------------------------------------------------------------
// 2. THE RESPECT-ENV LAW (--respect-env / VCPM_DISTRO_MODE=1)
// ---------------------------------------------------------------------------

static void test_respect_env() {
    const std::string root = "/tmp/vcpm-v16-r2-proj";
    const std::string bindir = "/tmp/vcpm-v16-r2-bin";
    const std::string cxxrec = "/tmp/vcpm-v16-r2-cxx-record.txt";
    const std::string arred = "/tmp/vcpm-v16-r2-ar-record.txt";
    fs::remove_all(root);
    fs::remove_all(bindir);
    fs::remove(cxxrec);
    fs::remove(arred);

    // The #ifdef oracle: the app reports whether the packager's CXXFLAGS
    // reached ITS compile — a flag that never lands reads as "missing".
    write_file(root + "/vcpm.json", R"JSON({
  "name": "respect1",
  "targets": {
    "app": { "type": "app", "src": ["src/main.cpp"], "deps": ["libx"] },
    "libx": { "type": "lib", "src": ["src/libx.cpp"] }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
int main() {
#ifdef FROM_CXXFLAGS
    std::printf("cxxflags honored\n");
#else
    std::printf("cxxflags missing\n");
#endif
    return 0;
}
)CPP");
    write_file(root + "/src/libx.cpp",
               "int libx_answer(void) { return 7; }\n");
    // The recording wrappers: CXX and AR overrides PROVEN by their records.
    write_file(bindir + "/cxxrec",
               "#!/bin/sh\necho \"$@\" >> '" + cxxrec + "'\n"
               "exec g++ \"$@\"\n");
    write_file(bindir + "/arrec",
               "#!/bin/sh\necho \"$@\" >> '" + arred + "'\n"
               "exec ar \"$@\"\n");
    const auto chmod1 = run("chmod +x '" + bindir + "/cxxrec'");
    const auto chmod2 = run("chmod +x '" + bindir + "/arrec'");
    CHECK_MSG(chmod1.code == 0 && chmod2.code == 0,
               "the recording wrappers are executable — got: " +
                   trim(chmod1.out) + trim(chmod2.out));

    const std::string pathenv = "PATH=\"" + bindir + ":$PATH\" ";

    // t1 BASELINE: no env, no switch → the flag never lands.
    const auto b1 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b1.code == 0, "the baseline build succeeds — got: " +
                                trim(b1.out));
    const auto r1 = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(contains(r1.out, "cxxflags missing"),
               "the baseline carries no packager flags — got: " +
                   trim(r1.out));

    // t2 THE SWITCH IS THE FLAG'S: env set, NO switch → still missing.
    const auto b2 = run("cd '" + root + "' && CXXFLAGS='-DFROM_CXXFLAGS' '" +
                        g_vcpm + "' build");
    CHECK_MSG(b2.code == 0, "the flag-less env build succeeds — got: " +
                                trim(b2.out));
    const auto r2 = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(contains(r2.out, "cxxflags missing"),
               "without the switch the env is folklore — got: " +
                   trim(r2.out));

    // t3 THE FLAG: --respect-env honors CXXFLAGS.
    const auto b3 = run("cd '" + root + "' && CXXFLAGS='-DFROM_CXXFLAGS' '" +
                        g_vcpm + "' build --respect-env");
    CHECK_MSG(b3.code == 0, "--respect-env build succeeds — got: " +
                                trim(b3.out));
    const auto r3 = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(contains(r3.out, "cxxflags honored"),
               "--respect-env honors CXXFLAGS — got: " + trim(r3.out));

    // t4 THE AMBIENT TWIN: VCPM_DISTRO_MODE=1, no flag.
    const auto b4 = run("cd '" + root + "' && VCPM_DISTRO_MODE=1 "
                        "CXXFLAGS='-DFROM_CXXFLAGS' '" +
                        g_vcpm + "' build");
    CHECK_MSG(b4.code == 0, "the ambient twin build succeeds — got: " +
                                trim(b4.out));
    const auto r4 = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(contains(r4.out, "cxxflags honored"),
               "VCPM_DISTRO_MODE=1 is the ambient twin — got: " +
                   trim(r4.out));

    // t5 THE TOOL OVERRIDES: CXX and AR are the packager's words. The
    // LDFLAGS value is the HOST's own linker dialect: -z now is GNU ld's
    // hardening word; ld64 answers it with "unknown options". The check
    // pins that the override RIDES — the flag's meaning is incidental.
#if defined(__APPLE__)
    const std::string ld_flag = "-Wl,-w";
#else
    const std::string ld_flag = "-Wl,-z,now";
#endif
    const auto b5 = run("cd '" + root + "' && " + pathenv +
                        "CXX='" + bindir + "/cxxrec' AR='" + bindir +
                        "/arrec' LDFLAGS='" + ld_flag + "' '" + g_vcpm +
                        "' build --respect-env");
    CHECK_MSG(b5.code == 0 && fs::exists(cxxrec),
               "the CXX override runs the recording wrapper — got: " +
                   trim(b5.out));
    CHECK_MSG(fs::exists(arred),
               "the AR override runs the recording wrapper — got: " +
                   (fs::exists(arred)
                        ? trim(run("cat '" + arred + "'").out)
                        : std::string("<absent>")));

    // t6 LDFLAGS ride the link rule (appended after the semantic flags —
    // the order law: distro hardening wins cleanly).
    std::ifstream in(root + "/.build/build.ninja");
    const std::string ninja((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(ninja, ld_flag),
               "LDFLAGS ride the link rule — got: " + ninja);

    fs::remove_all(root);
    fs::remove_all(bindir);
    fs::remove(cxxrec);
    fs::remove(arred);
}

// ---------------------------------------------------------------------------
// 3. THE DESTDIR LAW (--destdir)
// ---------------------------------------------------------------------------

static void test_destdir() {
    const std::string root = "/tmp/vcpm-v16-r3-proj";
    const std::string img = "/tmp/vcpm-v16-r3-img";
    fs::remove_all(root);
    fs::remove_all(img);

    // A lib with public headers + an app that consumes it (the family
    // oracle — a channel that cannot stage a real header/archive proves
    // nothing), and the app RUNS from its staged home.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "distro4",
  "version": "1.2.3",
  "targets": {
    "r3lib": {
      "type": "lib",
      "src": ["src/r3lib.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "r3app": { "type": "app", "src": ["src/r3app.cpp"], "deps": ["r3lib"] }
  },
  "install": { "targets": ["r3app", "r3lib"] }
})JSON");
    write_file(root + "/include/r3lib.hpp",
               "#pragma once\ninline int r3_answer() { return 42; }\n");
    write_file(root + "/src/r3lib.cpp",
               "#include \"r3lib.hpp\"\nint r3_marker = r3_answer();\n");
    write_file(root + "/src/r3app.cpp", R"CPP(#include <r3lib.hpp>
#include <cstdio>
int main() { std::printf("r3 says %d\n", r3_answer()); return 0; }
)CPP");

    // t1 THE LAW: --destdir stages under <destdir>/<prefix> — the binary
    // package's fakeroot. The app lands under the image, executable, and
    // RUNS from there (the staged bytes are the product, not a claim).
    const auto b = run("cd '" + root + "' && '" + g_vcpm +
                       "' install --prefix usr --destdir '" + img + "'");
    CHECK_MSG(b.code == 0, "--destdir install succeeds — got: " + trim(b.out));
    CHECK_MSG(fs::exists(img + "/usr/bin/r3app"),
              "the app stages under <destdir>/<prefix> — got: " +
                  (fs::exists(img + "/usr/bin/r3app")
                       ? std::string("<present>")
                       : trim(run("ls -R '" + img + "' 2>&1").out)));
    const auto r = run("'" + img + "/usr/bin/r3app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "r3 says 42"),
              "the staged app runs from its image home — got: " + trim(r.out));

    // t2 THE FAMILY: archive, public header, and .pc all land under the
    // image — the full staging shape, relocated.
    CHECK_MSG(fs::exists(img + "/usr/lib/libr3lib.a"),
              "the lib archive stages under the image — got: " + trim(b.out));
    CHECK_MSG(fs::exists(img + "/usr/include/r3lib/r3lib.hpp"),
              "the public header stages under the image — got: " +
                  trim(b.out));
    CHECK_MSG(fs::exists(img + "/usr/lib/pkgconfig/r3lib.pc"),
              "the .pc stages under the image — got: " + trim(b.out));

    // t3 THE PREFIX LAW: the .pc records the TARGET prefix — never the
    // staging root. A fakeroot-leaking .pc ships a broken package: the
    // consumer's pkg-config would point at a path that only exists in the
    // build sandbox.
    std::ifstream pc_in(img + "/usr/lib/pkgconfig/r3lib.pc");
    const std::string pc((std::istreambuf_iterator<char>(pc_in)),
                         std::istreambuf_iterator<char>());
    // THE REALPATH LAW: the .pc prefix is born from getcwd()'s answer —
    // the RESOLVED path (/private/tmp/... on a Mac, where /tmp is a
    // symlink). Compare like resolves.
    std::error_code pc_ec;
    const auto pc_root = fs::canonical(root, pc_ec);
    const std::string root_cmp = pc_ec ? root : pc_root.string();
    CHECK_MSG(contains(pc, "prefix=" + root_cmp + "/usr"),
              "the .pc records the TARGET prefix — got: " + pc);
    CHECK_MSG(!contains(pc, img),
              "the .pc never leaks the staging root — got: " + pc);

    // t4 THE RECEIPT LAW: staged under the image, and its bytes never name
    // the staging root (relative keys — no leakage by construction; proven,
    // not hoped).
    CHECK_MSG(fs::exists(img + "/usr/share/distro4/.vcpm-receipt.json"),
              "the receipt stages under the image — got: " + trim(b.out));
    std::ifstream rec_in(img + "/usr/share/distro4/.vcpm-receipt.json");
    const std::string receipt((std::istreambuf_iterator<char>(rec_in)),
                              std::istreambuf_iterator<char>());
    CHECK_MSG(!receipt.empty() && !contains(receipt, img),
              "the receipt never leaks the staging root — got: " + receipt);

    // t5 NO DESTDIR = UNCHANGED (the contract): files land directly
    // under the prefix; the .pc records that prefix; no image anywhere.
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm +
                        "' install --prefix usr2");
    CHECK_MSG(b2.code == 0, "the flag-less install still succeeds — got: " +
                                trim(b2.out));
    CHECK_MSG(fs::exists(root + "/usr2/bin/r3app"),
              "without --destdir the files land at the prefix — got: " +
                  trim(b2.out));
    std::ifstream pc2_in(root + "/usr2/lib/pkgconfig/r3lib.pc");
    const std::string pc2((std::istreambuf_iterator<char>(pc2_in)),
                          std::istreambuf_iterator<char>());
    CHECK_MSG(contains(pc2, "prefix=" + root_cmp + "/usr2"),
              "the flag-less .pc records its own prefix — got: " + pc2);

    // t6 THE AMBIENT TWIN (the spec): $DESTDIR defaults --destdir — the
    // packager's env owns the staging root without the flag (the universal
    // automake/debhelper convention; the spec's own words).
    const auto b3 = run("cd '" + root + "' && DESTDIR='" + img +
                        "-env' '" + g_vcpm + "' install --prefix usr3");
    CHECK_MSG(b3.code == 0, "the $DESTDIR install succeeds — got: " +
                                trim(b3.out));
    CHECK_MSG(fs::exists(img + "-env/usr3/bin/r3app"),
              "the ambient $DESTDIR stages under it — got: " + trim(b3.out));

    fs::remove_all(root);
    fs::remove_all(img);
    fs::remove_all(img + "-env");
}

// ---------------------------------------------------------------------------
// 4. THE OFFLINE VENDORED LANE (--offline --vendor-dir)
// ---------------------------------------------------------------------------

static void test_offline_vendor() {
    const std::string root = "/tmp/vcpm-v16-r4-proj";
    const std::string vendor = "/tmp/vcpm-v16-r4-vendor";
    const std::string bindir = "/tmp/vcpm-v16-r4-bin";
    const std::string gitrec = "/tmp/vcpm-v16-r4-git-record.txt";
    fs::remove_all(root);
    fs::remove_all(vendor);
    fs::remove_all(bindir);
    fs::remove(gitrec);

    // THE ORACLE'S SANITY: a RECORDING git shim shadows the real one at the
    // head of PATH (records + exit 1) — any git invocation is caught
    // red-handed. The established law: recording shims are the truth.
    write_file(bindir + "/git",
               "#!/bin/sh\necho \"$@\" >> '" + gitrec + "'\nexit 1\n");
    const auto chmodg = run("chmod +x '" + bindir + "/git'");
    CHECK_MSG(chmodg.code == 0,
              "the recording git shim is executable — got: " +
                  trim(chmodg.out));

    // The vendored package: a REAL source tree (the packager's pre-fetched
    // checkout — no .git, no network, no hope).
    write_file(vendor + "/vendlib/vcpm.json", R"JSON({
  "name": "vendlib",
  "std": "c++20",
  "targets": {
    "vendlib": {
      "type": "lib",
      "src": ["src/vendlib.cpp"],
      "publicIncludeDirs": ["include"]
    }
  }
})JSON");
    write_file(vendor + "/vendlib/include/vendlib.hpp",
               "#pragma once\ninline int vendlib_answer() { return 42; }\n");
    write_file(vendor + "/vendlib/src/vendlib.cpp",
               "#include \"vendlib.hpp\"\nint vendlib_marker = vendlib_answer();\n");

    // The consuming project: a git-kind dep whose url is .invalid — a clone
    // would die instantly; the url ITSELF proves the network is forbidden.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "distro5",
  "std": "c++20",
  "targets": {
    "r4app": { "type": "app", "src": ["src/r4app.cpp"] }
  },
  "deps": {
    "vendlib": { "git": "https://v16-r4.invalid/vendlib.git",
                 "rev": "0123456789abcdef0123456789abcdef01234567" }
  }
})JSON");
    write_file(root + "/src/r4app.cpp", R"CPP(#include <vendlib.hpp>
#include <cstdio>
int main() { std::printf("r4 says %d\n", vendlib_answer()); return 0; }
)CPP");
    write_file(root + "/notvendored.json", R"JSON({
  "name": "distro6",
  "std": "c++20",
  "targets": { "r4app": { "type": "app", "src": ["src/r4app.cpp"] } },
  "deps": { "notvendored": { "git": "https://v16-r4.invalid/none.git" } }
})JSON");

    const std::string env =
        "PATH=\"" + bindir + ":$PATH\" VCPKG_ROOT='' ";

    // t1 THE LANE: --offline --vendor-dir resolves the git dep from the
    // vendored copy IN PLACE; the app BUILDS and RUNS; git was NEVER invoked
    // (the record's absence is the direct proof — no clone, no fetch, no
    // rev-parse, no hope).
    const auto b = run("cd '" + root + "' && " + env + "'" + g_vcpm +
                       "' build --offline --vendor-dir '" + vendor + "'");
    CHECK_MSG(b.code == 0,
              "--offline --vendor-dir resolves the git dep — got: " +
                  trim(b.out));
    CHECK_MSG(!fs::exists(gitrec),
              "git was NEVER invoked offline — got: " +
                  (fs::exists(gitrec)
                       ? trim(run("cat '" + gitrec + "'").out)
                       : std::string("<absent>")));
    const auto r = run("'" + root + "/.build/bin/r4app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "r4 says 42"),
              "the offline-built app runs — got: " + trim(r.out));

    // t2 FAIL FAST: a git dep that is NOT vendored dies naming the dep and
    // the vendor path — a silent fallback to a clone would be a lie.
    const auto m = run("cd '" + root + "' && " + env + "'" + g_vcpm +
                       "' build --offline --vendor-dir '" +
                       vendor + "' notvendored.json");
    CHECK_MSG(m.code != 0, "an unvendored git dep dies — got: " + trim(m.out));
    CHECK_MSG(contains(m.out, "notvendored"),
              "the death names the dep — got: " + trim(m.out));

    // t3 THE PAIRING LAW: --offline without --vendor-dir dies naming the
    // pairing (no clones, no network, no silent fallback).
    const auto o = run("cd '" + root + "' && " + env + "'" + g_vcpm +
                       "' build --offline");
    CHECK_MSG(o.code != 0, "--offline without --vendor-dir dies — got: " +
                               trim(o.out));
    CHECK_MSG(contains(o.out, "--vendor-dir"),
              "the death names the pairing — got: " + trim(o.out));

    // t4 THE PAIRING LAW (other side): --vendor-dir without --offline dies
    // naming the pairing — a vendor dir means nothing online, and a silent
    // ignore is a lie.
    const auto v = run("cd '" + root + "' && " + env + "'" + g_vcpm +
                       "' build --vendor-dir '" + vendor + "'");
    CHECK_MSG(v.code != 0, "--vendor-dir without --offline dies — got: " +
                               trim(v.out));
    CHECK_MSG(contains(v.out, "--offline"),
              "the death names the pairing — got: " + trim(v.out));

    fs::remove_all(root);
    fs::remove_all(vendor);
    fs::remove_all(bindir);
    fs::remove(gitrec);
}

// ---------------------------------------------------------------------------
// 5. THE BOOTSTRAP INVARIANT
// ---------------------------------------------------------------------------
//
// The eternal law: a clean checkout with NO pre-installed vcpm cold-compiles
// vcpm + the bundled plugin with only a C++20 compiler + the vendored
// nlohmann + make — source-only distros never face a circular bootstrap.
// And the sync law: vcpm.json declares the test surface (tests/*.cpp); the
// bootstrap Makefile must build EVERY suite AND ride it in `all` — a suite
// the bootstrap never builds is a suite that never existed for a distro.

static void test_bootstrap_invariant() {
    // The repo root, derived from the product under test (build/vcpm -> root).
    std::error_code ec;
    const fs::path vcpm_abs = fs::canonical(fs::path(g_vcpm), ec);
    if (ec) {
        CHECK_MSG(false, "cannot canonicalize the product path for the gate");
        return;
    }
    const fs::path repo = vcpm_abs.parent_path().parent_path();

    const std::string tmp = "/tmp/vcpm-v16-r5-cold";
    fs::remove_all(tmp);

    // THE SYNC LAW (read FIRST — it is the drift-catcher): every
    // tests/test_*.cpp rides a Makefile rule AND the `all` target.
    std::ifstream mk(repo / "Makefile");
    const std::string mktext((std::istreambuf_iterator<char>(mk)),
                             std::istreambuf_iterator<char>());
    std::string all_line;
    {
        std::istringstream ls(mktext);
        std::string line;
        while (std::getline(ls, line))
            if (line.rfind("all:", 0) == 0) {
                all_line = line;
                break;
            }
    }
    CHECK_MSG(!all_line.empty(), "the Makefile HAS an `all` target");
    for (const auto& e : fs::directory_iterator(repo / "tests")) {
        if (!e.is_regular_file()) continue;
        const std::string f = e.path().filename().string();
        if (f.rfind("test_", 0) != 0 || f.size() < 9 ||
            f.compare(f.size() - 4, 4, ".cpp") != 0)
            continue;
        const std::string bin = f.substr(0, f.size() - 4);
        CHECK_MSG(mktext.find("$(BUILD)/" + bin + ":") != std::string::npos,
                  "the Makefile has a rule for " + bin);
        CHECK_MSG(all_line.find("$(BUILD)/" + bin) != std::string::npos,
                  "`all` rides " + bin);
    }

    // THE CLEAN CHECKOUT: sources + Makefile + manifest only — no build/,
    // no .git, no pre-installed vcpm anywhere in sight.
    fs::create_directories(tmp, ec);
    bool copied = !ec;
    if (copied)
        for (const char* part : {"src", "third_party", "tests"}) {
            fs::copy(repo / part, fs::path(tmp) / part,
                     fs::copy_options::recursive, ec);
            if (ec) { copied = false; break; }
        }
    if (copied) {
        fs::copy_file(repo / "Makefile", fs::path(tmp) / "Makefile",
                      fs::copy_options::overwrite_existing, ec);
        if (ec) copied = false;
    }
    if (copied) {
        fs::copy_file(repo / "vcpm.json", fs::path(tmp) / "vcpm.json",
                      fs::copy_options::overwrite_existing, ec);
        if (ec) copied = false;
    }
    CHECK_MSG(copied,
              "the clean checkout is assembled — got: " + ec.message());
    if (!copied) return;

    // THE COLD COMPILE: the bootstrap moment — `make` with nothing but a
    // C++20 compiler, the vendored nlohmann, and make itself.
    const auto m = run("make -C '" + tmp + "' -j4");
    CHECK_MSG(m.code == 0, "a clean checkout cold-compiles — got: " +
                               trim(m.out));
    CHECK_MSG(fs::exists(tmp + "/build/vcpm"),
              "the cold-built vcpm exists — got: " + trim(m.out));
    CHECK_MSG(fs::exists(tmp + "/build/vcpm-plugin-glsl"),
              "the bundled plugin cold-compiles — got: " + trim(m.out));
    const auto v = run("'" + tmp + "/build/vcpm' --version");
    CHECK_MSG(v.code == 0 && contains(v.out, "vcpm"),
              "the cold-built vcpm runs — got: " + trim(v.out));

    fs::remove_all(tmp);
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
    test_system_deps();
    test_respect_env();
    test_destdir();
    test_offline_vendor();
    test_bootstrap_invariant();
    return harness::summary("test_distro_packaging");
}