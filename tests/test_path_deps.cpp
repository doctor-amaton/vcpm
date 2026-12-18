// tests/test_path_deps.cpp — path deps, consumed in place
//
// The laws pinned here, each a claim the implementation must honor:
//   1. AMBIENT CONSUMPTION — a deps value {"path": "..."} names a sibling
//      vcpm package. Its LIB targets are lowered into the root graph as
//      first-class targets (compiled into .build/bin like any local lib);
//      its public include dirs ride EVERY compiled edge; its archives ride
//      EVERY app/test link edge (objects, internal deps, path-dep libs,
//      then the outside world — the link-order law extends, unbroken).
//      Only lib targets lower: the dep's own apps/tests/custom targets are
//      the dep's business, never the root graph's (proof: a dep app with
//      ghost sources cannot fail the root build).
//   2. PATH REWRITING — the dep's src/include patterns are project-root
//      relative BY LAW; merging rewrites them root-relative ("../dep/src/
//      *.cpp"), so the emitter's globs, -I flags, and ninja edges all
//      speak one coordinate system. Absolute entries pass through.
//   3. ONE NAMESPACE — target names are unique across the merged graph:
//      a collision between the root and a dep (or two deps) dies with a
//      diagnostic naming the claimant manifests. A path-dep CYCLE dies,
//      naming the chain.
//   4. HONEST DEATH — a missing dep manifest dies naming the path. A dep
//      with a bad schema dies with the DEP's own file:line:col. (The
//      git kind became resolvable — against a dead url it dies with
//      git's own words, pinned below. Root-level registry-kind
//      deps RESOLVE via composed-url forwarding, pinned in
//      test_registries.cpp; only registry deps nested inside a path
//      dep still refuse "not yet resolvable".)
//   5. CHANNEL SEPARATION — a path-only manifest has NO vcpkg-channel
//      deps: `vcpm install` answers "nothing to install" without ever
//      consulting vcpkg (probed with a hermetic PATH). The dep's own
//      vcpkg-channel deps merge into the root's resolution guard: a
//      pre-install build says "nothing is installed; run `vcpm install`
//      first" — the law flows through the merge.
//   6. PURITY — `vcpm validate` stays schema-only: a path dep pointing
//      into the void validates fine (the filesystem is a BUILD-time fact).
//
// Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (house style)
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

static std::string read_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v13path-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    for (size_t i = 0; i < sizeof(tmpl) - 1; ++i) buf[i] = tmpl[i];
    buf[sizeof(tmpl) - 1] = '\0';
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

// The sibling-package fixture. Layout under one tmp root:
//   dep/    — the package: lib dep_math (public header), app dep_app
//             (GHOST sources — proof apps never lower)
//   other/  — a second package, reachable only transitively (dep → other)
//   root/   — the consumer: app main_app, dep {"path": "../dep"}
struct fixture {
    std::string tmp;
    std::string root, dep, other;
    std::string root_manifest, dep_manifest, other_manifest;
};

static fixture make_fixture(const std::string& root_deps_json) {
    fixture f;
    f.tmp = make_tmpdir();
    if (f.tmp.empty()) return f;
    f.root = f.tmp + "/root";
    f.dep = f.tmp + "/dep";
    f.other = f.tmp + "/other";
    f.root_manifest = f.root + "/vcpm.json";
    f.dep_manifest = f.dep + "/vcpm.json";
    f.other_manifest = f.other + "/vcpm.json";

    write_file(f.dep_manifest, R"({
  "name": "dep-math",
  "std": "c++20",
  "targets": {
    "dep_math": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "dep_app": {"type": "app", "src": ["ghost/nothing/*.cpp"]}
  }
})");
    write_file(f.dep + "/src/math.cpp",
               "extern \"C\" int dep_math_add(int a, int b) { return a + b; }\n");
    write_file(f.dep + "/include/dep/math.hpp",
               "#pragma once\nextern \"C\" int dep_math_add(int a, int b);\n");
    write_file(f.other_manifest, R"({
  "name": "other-pkg",
  "std": "c++20",
  "targets": {
    "other_lib": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    }
  }
})");
    write_file(f.other + "/src/other.cpp",
               "extern \"C\" int other_mult(int a) { return a * 10; }\n");
    write_file(f.other + "/include/other/other.hpp",
               "#pragma once\nextern \"C\" int other_mult(int a);\n");
    write_file(f.root_manifest,
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": )") + root_deps_json + "\n}");
    write_file(f.root + "/src/main.cpp",
               "#include <dep/math.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", dep_math_add(2, 3));"
               " return 0; }\n");
    return f;
}

// ---------------------------------------------------------------------------
// 1. ambient consumption — the dep's lib is a first-class citizen
// ---------------------------------------------------------------------------

static void test_path_dep_consumes_in_place() {
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "path-dep build exits 0: " + b.out);

    // The proof of consumption: the binary runs and the dep's math works.
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "staged... er, built app runs: " + r.out);
    CHECK(r.out.find("5") != std::string::npos);

    // The graph speaks root-relative coordinates: the dep's sources are
    // root-relative inputs ("../dep/src/math.cpp"), the dep's public
    // include dir rides as -I../dep/include.
    const std::string ninja =
        read_bytes(fs::path(f.root) / ".build" / "build.ninja");
    CHECK(ninja.find("../dep/src/math.cpp") != std::string::npos);
    CHECK(ninja.find("-I../dep/include") != std::string::npos);

    // Only LIB targets lower: the dep's ghost-source app is NOT in the
    // graph (if it were, the build would have died planning it).
    CHECK(!fs::exists(fs::path(f.root) / ".build" / "bin" / "dep_app"));
    CHECK(fs::exists(fs::path(f.root) / ".build" / "bin" / "libdep_math.a"));
}

static void test_path_dep_absolute() {
    const fixture f = make_fixture("{}");
    if (f.tmp.empty()) return;
    // Rewrite the root manifest with an ABSOLUTE path dep.
    write_file(f.root_manifest,
               std::string(R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": {"dep-math": {"path": )") +
               "\"" + f.dep + "\"" + std::string(R"(}}
})"));
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "absolute path-dep build exits 0: " + b.out);
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK(r.out.find("5") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 2. one namespace — collisions and cycles die honestly
// ---------------------------------------------------------------------------

static void test_target_name_collision_dies() {
    // The root claims "dep_math" for itself: the merged graph would have
    // two claimants on one name. One namespace, one truth: dead.
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;
    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]},
    "dep_math": {"type": "lib", "src": ["src/main.cpp"]}
  },
  "deps": {"dep-math": {"path": "../dep"}}
})");
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "collision dies");
    CHECK(b.out.find("dep_math") != std::string::npos);
    CHECK(b.out.find("claimed") != std::string::npos);
}

static void test_cycle_dies() {
    // root → dep (path), dep → root (path): the graph is a circle.
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;
    write_file(f.dep_manifest, R"({
  "name": "dep-math",
  "std": "c++20",
  "targets": {
    "dep_math": {"type": "lib", "src": ["src/*.cpp"]}
  },
  "deps": {"rootproj": {"path": "../root"}}
})");
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "cycle dies");
    CHECK(b.out.find("cycle") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 3. honest failure shapes
// ---------------------------------------------------------------------------

static void test_missing_dep_manifest_is_honest() {
    const fixture f = make_fixture(R"({"dep-math": {"path": "../ghost-dep"}})");
    if (f.tmp.empty()) return;
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "missing dep manifest dies");
    CHECK(b.out.find("no vcpm.json") != std::string::npos);
    CHECK(b.out.find("ghost-dep") != std::string::npos);
}

static void test_dep_bad_schema_reports_dep_origin() {
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;
    // The dep's own manifest is schema-broken: the diagnostics must carry
    // the DEP's file:line:col — total parser, honest origin, no mystery.
    write_file(f.dep_manifest,
               R"({
  "name": "dep-math",
  "bogusTop": 1
})");
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "schema-broken dep dies");
    CHECK(b.out.find(f.dep_manifest) != std::string::npos);
    CHECK(b.out.find("unknown field") != std::string::npos);
}

static void test_source_kinds_refused_honestly() {
    // The git kind is RESOLVABLE now — against a dead url it dies
    // honestly, with git's own words and the url named. Root-level
    // registry-kind deps resolve via composed-url forwarding (pinned in
    // test_registries.cpp); only registry deps nested inside a path
    // dep still die "not yet resolvable".
    const fixture f = make_fixture(
        R"({"vcpm-net": {"git": "file:///nonexistent-vcpm-r1/dead.git"}})");
    if (f.tmp.empty()) return;
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "git dep with dead url dies at build");
    CHECK(b.out.find("nonexistent-vcpm-r1") != std::string::npos);
    auto i = run(g_vcpm + " install " + f.root_manifest);
    CHECK_MSG(i.code != 0, "git dep with dead url dies at install");
    CHECK(i.out.find("nonexistent-vcpm-r1") != std::string::npos);
}

// ---------------------------------------------------------------------------
// A path dep that declares a prebuilt dep of its own — the laf-declares-skia
// shape. The prebuilt kind rides the VENDOR lane at the ROOT: the root
// declares whatever prebufts the merged graph needs, and resolve_prebuilt_deps
// answers them. The merger's jurisdiction is path/git/registry lowering plus
// vcpkg-channel flow — a nested prebuilt/sdk is NOT its business and must not
// die "not yet resolvable". (RED: merge_one rejected every non-empty kind that
// was not path/git/registry, so laf's prebuilt skia killed the merge before a
// single aseprite source could compile.)
// ---------------------------------------------------------------------------

static void test_path_dep_prebuilt_dep_rides_the_vendor_lane() {
    fixture f;
    f.tmp = make_tmpdir();
    if (f.tmp.empty()) return;
    f.root = f.tmp + "/root";
    f.dep = f.tmp + "/dep";
    f.root_manifest = f.root + "/vcpm.json";
    f.dep_manifest = f.dep + "/vcpm.json";

    // The DEP declares a prebuilt dep. The url is a dead TLD on purpose —
    // the merger must SKIP it, never fetch it: the vendor lane owns prebufts,
    // and a dep's nested prebuilt is the root's concern, not the merger's.
    write_file(f.dep_manifest, R"({
  "name": "dep-math",
  "std": "c++20",
  "deps": {
    "dep-skia": {
      "prebuilt": "https://example.invalid/dep-skia.zip",
      "version": "1.0",
      "sha256": "0000000000000000000000000000000000000000000000000000000000000000",
      "libsPosix": ["dep-skia"]
    }
  },
  "targets": {
    "dep_math": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    }
  }
})");
    write_file(f.dep + "/src/math.cpp",
               "extern \"C\" int dep_math_add(int a, int b) { return a + b; }\n");
    write_file(f.dep + "/include/dep/math.hpp",
               "#pragma once\nextern \"C\" int dep_math_add(int a, int b);\n");
    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "main_app": {"type": "app", "src": ["src/main.cpp"]}
  },
  "deps": {"dep-math": {"path": "../dep"}}
})");
    write_file(f.root + "/src/main.cpp",
               "#include <dep/math.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", dep_math_add(2, 3));"
               " return 0; }\n");

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0,
              "a path dep declaring a prebuilt dep must build — the prebuilt "
              "rides the vendor lane, not the merger: " + b.out);
    CHECK(b.out.find("not yet resolvable") == std::string::npos);

    // The proof it truly lowered + linked: the app runs and the math works.
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "built app runs: " + r.out);
    CHECK(r.out.find("5") != std::string::npos);
}

// ---------------------------------------------------------------------------
// A path dep that declares its OWN "probes" block — the laf-declares-config.h
// shape. The dep's headers #include the generated config (base/config.h);
// without the probes lowered, EVERY lowered edge dies "No such file". The
// merger records the demand (resolution never writes — the generation law);
// build.cpp measures it at generate time, writes <build>/generated/<pkg>/
// <header>, and wires the dir into EVERY built-in target (the root-probe WIRE
// precedent, per package). The verdicts must be MEASURED, not blanket: a
// passing check defines, a failing check stays undef. (RED: the merger dropped
// the dep's probes block entirely, so laf's base/config.h was never generated
// and the lowered laf-base died on it.)
// ---------------------------------------------------------------------------

static void test_path_dep_probes_lower_and_wire() {
    fixture f;
    f.tmp = make_tmpdir();
    if (f.tmp.empty()) return;
    f.root = f.tmp + "/root";
    f.dep = f.tmp + "/dep";
    f.root_manifest = f.root + "/vcpm.json";
    f.dep_manifest = f.dep + "/vcpm.json";

    // The DEP declares probes: one check that MUST pass (stdint.h is
    // universal) and one that MUST fail (a header that does not exist). The
    // verdicts prove the measurement is honest, not a wall of #defines.
    write_file(f.dep_manifest, R"({
  "name": "dep-probed",
  "std": "c++20",
  "probes": {
    "header": "dep_config.h",
    "checks": [
      {"define": "HAVE_STDINT_H", "hasHeader": "stdint.h"},
      {"define": "DEP_NO_SUCH_HEADER", "hasHeader": "definitely_not_a_real_header_xyz.h"}
    ]
  },
  "targets": {
    "dep_probed": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    }
  }
})");
    // The dep's source #includes the GENERATED header and hard-fails on a
    // wrong verdict — so a missing/false config is a compile death, not a
    // silent miscompile.
    write_file(f.dep + "/src/math.cpp",
               "#include \"dep_config.h\"\n"
               "#if !defined(HAVE_STDINT_H)\n"
               "#error \"dep probe verdict missing: HAVE_STDINT_H\"\n"
               "#endif\n"
               "#if defined(DEP_NO_SUCH_HEADER)\n"
               "#error \"dep probe verdict false: DEP_NO_SUCH_HEADER\"\n"
               "#endif\n"
               "extern \"C\" int dep_math_add(int a, int b) { return a + b; }\n");
    write_file(f.dep + "/include/dep/math.hpp",
               "#pragma once\nextern \"C\" int dep_math_add(int a, int b);\n");

    // The ROOT declares a LIB target that includes the dep's generated
    // header — the fixmath-lib scenario: ambient injection covers app/test,
    // but a root lib needs the generated dir too (the WIRE reaches every
    // built-in target). It links the dep's math via an extern declaration.
    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "root_lib": {"type": "lib", "src": ["src/root_lib.cpp"]},
    "main_app": {"type": "app", "src": ["src/main.cpp"], "deps": ["root_lib"]}
  },
  "deps": {"dep-probed": {"path": "../dep"}}
})");
    write_file(f.root + "/src/root_lib.cpp",
               "#include \"dep_config.h\"\n"
               "#if !defined(HAVE_STDINT_H)\n"
               "#error \"dep generated dir not wired into a root LIB target\"\n"
               "#endif\n"
               "extern \"C\" int dep_math_add(int a, int b);\n"
               "extern \"C\" int root_lib_add(int a, int b) { return dep_math_add(a, b); }\n");
    write_file(f.root + "/src/main.cpp",
               "extern \"C\" int root_lib_add(int a, int b);\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", root_lib_add(2, 3)); return 0; }\n");

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0,
              "a path dep declaring probes must build — the dep's generated "
              "config rides the merged graph: " + b.out);
    CHECK(b.out.find("dep_config.h") == std::string::npos);

    // The proof the verdicts were MEASURED: the generated header carries the
    // passing define and the failing undef, at <build>/generated/<pkg>/.
    std::string hdr = read_bytes(fs::path(f.root) / ".build/generated/dep-probed/dep_config.h");
    CHECK_MSG(hdr.find("#define HAVE_STDINT_H 1") != std::string::npos,
              "passing probe verdict is a #define: " + hdr);
    CHECK_MSG(hdr.find("/* #undef DEP_NO_SUCH_HEADER */") != std::string::npos,
              "failing probe verdict stays undef: " + hdr);

    // The proof it truly lowered + linked + wired: the app runs.
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "built app runs: " + r.out);
    CHECK(r.out.find("5") != std::string::npos);
}

// ---------------------------------------------------------------------------
// A path dep lib's PUBLIC include dirs ride EVERY compiled edge — including a
// ROOT LIB target's. The ambient law's includes half: a root lib canNOT
// declare the lowered lib as a dep (the cross-target law dies at parse), and
// it canNOT take the app/test ambient deps injection (a lib->lib ambient dep
// would cycle the lib graph, which must be a DAG). So the merger feeds the
// ambient libs' public include dirs to every lib target through include_dirs
// — pure -I paths, no link/DAG impact. (RED: the ambient injection only
// touched app/test, so a root lib's edge saw none of the dep's public headers
// and died "No such file" on the first laf header.)
// ---------------------------------------------------------------------------

static void test_path_dep_public_includes_ride_a_root_lib() {
    fixture f;
    f.tmp = make_tmpdir();
    if (f.tmp.empty()) return;
    f.root = f.tmp + "/root";
    f.dep = f.tmp + "/dep";
    f.root_manifest = f.root + "/vcpm.json";
    f.dep_manifest = f.dep + "/vcpm.json";

    // The DEP exposes a public header (publicIncludeDirs ["include"]).
    write_file(f.dep_manifest, R"({
  "name": "dep-pubinc",
  "std": "c++20",
  "targets": {
    "dep_pubinc": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    }
  }
})");
    write_file(f.dep + "/src/pub.cpp",
               "extern \"C\" int dep_pubinc_add(int a, int b) { return a + b; }\n");
    write_file(f.dep + "/include/dep/pub.hpp",
               "#pragma once\nextern \"C\" int dep_pubinc_add(int a, int b);\n");

    // The ROOT declares a LIB target that includes the dep's PUBLIC header
    // and calls into it — WITHOUT declaring any dep (the cross-target law
    // forbids naming the lowered target). The ambient include must reach it.
    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "root_lib": {"type": "lib", "src": ["src/root_lib.cpp"]},
    "main_app": {"type": "app", "src": ["src/main.cpp"], "deps": ["root_lib"]}
  },
  "deps": {"dep-pubinc": {"path": "../dep"}}
})");
    write_file(f.root + "/src/root_lib.cpp",
               "#include <dep/pub.hpp>\n"
               "extern \"C\" int root_lib_add(int a, int b) { return dep_pubinc_add(a, b); }\n");
    write_file(f.root + "/src/main.cpp",
               "extern \"C\" int root_lib_add(int a, int b);\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", root_lib_add(20, 22)); return 0; }\n");

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0,
              "a root LIB target consumes a path-dep lib's public include "
              "ambiently (no declared dep): " + b.out);
    CHECK(b.out.find("dep/pub.hpp") == std::string::npos);

    // The proof it truly linked: the app runs (root_lib -> dep_pubinc).
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "built app runs: " + r.out);
    CHECK(r.out.find("42") != std::string::npos);
}

// ---------------------------------------------------------------------------
// A path dep's GLOBAL "defines" ride its lowered targets. In the dep's OWN
// manifest the top-level defines ride every target (the global channel);
// lowered into the root, the global channel is the ROOT's — so the dep's
// defines must ride its targets PER-TARGET. Without this, a dep whose headers
// are define-gated (the laf "#if LAF_LINUX -> #include <map>" shape) dies on
// the very first guarded include. And the scoping is sacred: the dep's
// defines must NOT leak into the ROOT's targets (a root target that sees the
// dep's macro is a violation). (RED: merge_one dropped the dep's defines
// entirely, so laf's LAF_LINUX-gated <map>/<cstring> never arrived.)
// ---------------------------------------------------------------------------

static void test_path_dep_global_defines_ride_its_targets() {
    fixture f;
    f.tmp = make_tmpdir();
    if (f.tmp.empty()) return;
    f.root = f.tmp + "/root";
    f.dep = f.tmp + "/dep";
    f.root_manifest = f.root + "/vcpm.json";
    f.dep_manifest = f.dep + "/vcpm.json";

    // The DEP declares a global define (with a value) and a lib whose source
    // hard-fails unless the define arrived with the right value.
    write_file(f.dep_manifest, R"({
  "name": "dep-defs",
  "std": "c++20",
  "defines": ["DEP_LEVEL=7"],
  "targets": {
    "dep_defs": {
      "type": "lib",
      "src": ["src/*.cpp"],
      "publicIncludeDirs": ["include"]
    }
  }
})");
    write_file(f.dep + "/src/feat.cpp",
               "#if !defined(DEP_LEVEL) || DEP_LEVEL != 7\n"
               "#error \"dep global defines did not ride the lowered target\"\n"
               "#endif\n"
               "extern \"C\" int dep_level() { return DEP_LEVEL; }\n");
    write_file(f.dep + "/include/dep/defs.hpp",
               "#pragma once\nextern \"C\" int dep_level();\n");

    // The ROOT declares a LIB target that FAILS if the dep's define leaked
    // into it (the scoping law), plus an app that consumes the dep.
    write_file(f.root_manifest, R"({
  "name": "rootproj",
  "std": "c++20",
  "targets": {
    "root_lib": {"type": "lib", "src": ["src/root_lib.cpp"]},
    "main_app": {"type": "app", "src": ["src/main.cpp"], "deps": ["root_lib"]}
  },
  "deps": {"dep-defs": {"path": "../dep"}}
})");
    write_file(f.root + "/src/root_lib.cpp",
               "#ifdef DEP_LEVEL\n"
               "#error \"dep global defines LEAKED into a root target\"\n"
               "#endif\n"
               "extern \"C\" int root_ok() { return 1; }\n");
    write_file(f.root + "/src/main.cpp",
               "#include <dep/defs.hpp>\n"
               "extern \"C\" int root_ok();\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d %d\\n\", dep_level(), root_ok()); return 0; }\n");

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0,
              "a path dep's global defines ride its lowered targets (and do "
              "NOT leak into root targets): " + b.out);

    // The proof it truly linked + the define carried its VALUE: the app runs.
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "built app runs: " + r.out);
    CHECK(r.out.find("7 1") != std::string::npos);
}

static void test_validate_stays_pure() {
    // validate() is the schema contract, not the filesystem: a path dep
    // pointing into the void validates fine. FS facts die at BUILD time.
    const fixture f = make_fixture(R"({"dep-math": {"path": "../ghost-dep"}})");
    if (f.tmp.empty()) return;
    auto v = run(g_vcpm + " validate " + f.root_manifest);
    CHECK_MSG(v.code == 0, "validate stays pure: " + v.out);
}

// ---------------------------------------------------------------------------
// 4. channel separation — path-only means vcpkg-free
// ---------------------------------------------------------------------------

static void test_path_only_install_never_touches_vcpkg() {
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;

    // Hermetic PATH: no vcpkg, no pkg-config — if install consulted
    // either, it would die. It must answer "nothing to install" instead.
    const std::string empty_bin = f.tmp + "/empty-bin";
    fs::create_directories(empty_bin);
    const char* old_path = std::getenv("PATH");
    const std::string saved = old_path ? old_path : "";
    setenv("PATH", empty_bin.c_str(), 1);
    auto i = run(g_vcpm + " install " + f.root_manifest);
    if (old_path)
        setenv("PATH", saved.c_str(), 1);
    else
        unsetenv("PATH");
    CHECK_MSG(i.code == 0, "path-only install exits 0: " + i.out);
    CHECK(i.out.find("no vcpkg-channel dependencies") != std::string::npos);
    CHECK(i.out.find("nothing to install") != std::string::npos);
}

static void test_dep_vcpkg_channel_dep_flows_through_guard() {
    // The dep declares a vcpkg-channel dep of its own. The root build
    // must flow it through the resolution guard: pre-install, that
    // guard says "nothing is installed; run `vcpm install` first".
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;
    write_file(f.dep_manifest, R"({
  "name": "dep-math",
  "std": "c++20",
  "targets": {
    "dep_math": {"type": "lib", "src": ["src/*.cpp"]}
  },
  "deps": {"zlib": "*"}
})");
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code != 0, "unresolved vcpkg channel dies");
    CHECK(b.out.find("nothing is installed") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 5. transitive path deps — root → dep → other
// ---------------------------------------------------------------------------

static void test_transitive_path_deps() {
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;
    // The dep depends on its sibling via a path RELATIVE TO THE DEP.
    write_file(f.dep_manifest, R"({
  "name": "dep-math",
  "std": "c++20",
  "targets": {
    "dep_math": {"type": "lib", "src": ["src/*.cpp"], "publicIncludeDirs": ["include"]}
  },
  "deps": {"other-pkg": {"path": "../other"}}
})");
    write_file(f.root + "/src/main.cpp",
               "#include <dep/math.hpp>\n"
               "#include <other/other.hpp>\n"
               "#include <cstdio>\n"
               "int main() { std::printf(\"%d\\n\", other_mult(dep_math_add(2, 3)));"
               " return 0; }\n");

    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "transitive path-dep build exits 0: " + b.out);
    const std::string ninja =
        read_bytes(fs::path(f.root) / ".build" / "build.ninja");
    // root-relative coordinates all the way down: "../other/src/other.cpp"
    CHECK(ninja.find("../other/src/other.cpp") != std::string::npos);
    CHECK(ninja.find("-I../other/include") != std::string::npos);
    CHECK(fs::exists(fs::path(f.root) / ".build" / "bin" / "libother_lib.a"));
    auto r = run(f.root + "/.build/bin/main_app");
    CHECK(r.out.find("50") != std::string::npos); // other_mult(5) == 50
}

// ---------------------------------------------------------------------------
// 6. ambient shared libs ride like any shared target dep
// ---------------------------------------------------------------------------

static void test_ambient_shared_lib() {
    const fixture f = make_fixture(R"({"dep-math": {"path": "../dep"}})");
    if (f.tmp.empty()) return;
    // The dep's lib is SHARED: the root app must link it with -l + rpath
    // and run with LD_LIBRARY_PATH stripped (the law, ambient).
    write_file(f.dep_manifest, R"({
  "name": "dep-math",
  "std": "c++20",
  "targets": {
    "dep_math": {"type": "lib", "linkage": "shared", "src": ["src/*.cpp"], "publicIncludeDirs": ["include"]}
  }
})");
    auto b = run(g_vcpm + " build " + f.root_manifest);
    CHECK_MSG(b.code == 0, "ambient shared build exits 0: " + b.out);
    const std::string ninja =
        read_bytes(fs::path(f.root) / ".build" / "build.ninja");
    CHECK(ninja.find("-llibdep_math") != std::string::npos ||
          ninja.find("-ldep_math") != std::string::npos);
    CHECK(fs::exists(fs::path(f.root) / ".build" / "bin" / "libdep_math.so"));
    auto r = run("env -u LD_LIBRARY_PATH " + f.root + "/.build/bin/main_app");
    CHECK_MSG(r.code == 0, "ambient shared app runs via rpath: " + r.out);
    CHECK(r.out.find("5") != std::string::npos);
}

// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    unsetenv("VCPM_PREFIX"); // hermetic: the shell's env never leaks in

    test_path_dep_consumes_in_place();
    test_path_dep_absolute();
    test_target_name_collision_dies();
    test_cycle_dies();
    test_missing_dep_manifest_is_honest();
    test_dep_bad_schema_reports_dep_origin();
    test_source_kinds_refused_honestly();
    test_path_dep_prebuilt_dep_rides_the_vendor_lane();
    test_path_dep_probes_lower_and_wire();
    test_path_dep_public_includes_ride_a_root_lib();
    test_path_dep_global_defines_ride_its_targets();
    test_validate_stays_pure();
    test_path_only_install_never_touches_vcpkg();
    test_dep_vcpkg_channel_dep_flows_through_guard();
    test_transitive_path_deps();
    test_ambient_shared_lib();

    return harness::summary("test_path_deps");
}