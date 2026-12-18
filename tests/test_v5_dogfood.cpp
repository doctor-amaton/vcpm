// tests/test_v5_dogfood.cpp — the V5 contract: diesel dogfood reveals it.
//
// V5's first failing test demanded a schema shape the V0–V4 schema never had:
// diesel needs yoga, and yoga — system, vcpkg port, upstream CMake — ships NO
// pkg-config file anywhere in the chain. V3's law says link flags come from
// pkg-config; this suite pins the honest exception, declared in the manifest,
// never guessed by the resolver:
//
//   1. DEP FORMS — a top-level dep value is EITHER a string (version spec;
//      resolved through pkg-config, the V3 law stands) OR an object
//      { "libs": [name, ...] } (the no-pkg-config channel: vcpm synthesizes
//      -I<installed>/<triplet>/include, -L<installed>/<triplet>/lib and one
//      -l<name> per entry from the vcpkg layout PROTOCOL — documented layout,
//      not filename archaeology).
//   2. CLOSED SCHEMA — unknown fields inside a dep object die at parse time
//      with a position, same law as every other object.
//   3. RAW FLAGS NEVER LEAK INTO THE MANIFEST — libs entries are bare library
//      names; "-lyogacore" is rejected. The manifest holds names, the emitter
//      holds flags.
//   4. LINK ORDER IS SEMANTIC — libs entries keep declaration order
//      (-lfoo -lbar is not commutative).
//   5. THE CHANNEL IS INDEPENDENT — resolving a libs-form dep NEVER invokes
//      pkg-config. Pinned with a poison spy: a failing pkg-config on PATH must
//      not matter to a libs-form-only project.
//   6. INSTALL IS THE CHANNEL — the generated .dependencies/vcpkg.json lists
//      every declared dep; libs-form deps enter as bare names (vcpkg's
//      baseline registry pins versions, the manifest need not).
//   7. HONOR E2E — the proof is not string-matching: a real project compiles,
//      links against fabricated static archives, and its binary runs.
//
// Magic numbers are evidence: every literal below is a claim the implementation
// must honor.

#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "harness.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <sys/wait.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (same house style as test_v3_install.cpp)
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

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

static bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v5-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

static bool message_contains(const std::vector<vcpm::json::error>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.message.find(needle) != std::string::npos) return true;
    return false;
}

// ---------------------------------------------------------------------------
// the V5 shim: fabricates a triplet that mixes BOTH dep channels
// ---------------------------------------------------------------------------
//
// For every triplet listed in SHIM_TRIPLETS the shim fabricates:
//   - fakelib: a real .pc + header + static archive (the string-form dep
//     resolves through the REAL pkg-config, exactly as in the V3 suite);
//   - yoga:     a header + static archive with NO .pc anywhere (the
//     libs-form dep). This is the shape of the real facebook/yoga port:
//     vcpkg_cmake_install, CMake config only, no pkgconfig.
// SHIM_TRIPLETS (default "x64-linux") controls the triplet dirs; the same env
// knob as V3 keeps the suites interchangeable.

static const char* k_shim_script = R"SHIM(#!/bin/bash
rec="${SHIM_RECORD:?SHIM_RECORD must be set by the caller}"
mkdir -p "$rec"
printf '%s\n' "$@" > "$rec/argv"
pwd > "$rec/cwd"
env | sort > "$rec/env"
if [ -f vcpkg.json ]; then cp vcpkg.json "$rec/vcpkg.json"; fi
triplets="${SHIM_TRIPLETS:-x64-linux}"
for t in $triplets; do
  root="$PWD/vcpkg_installed/$t"
  mkdir -p "$root/include" "$root/lib/pkgconfig"
  # --- the string-form channel: real .pc, real header, real archive ---
  printf '#pragma once\nint fakelib_double(int);\n' > "$root/include/fakelib.h"
  printf 'prefix=%s\nName: fakelib\nDescription: fake dependency for vcpm V5 tests\nVersion: 1.0.0\nCflags: -I${prefix}/include\nLibs: -L${prefix}/lib -lfakelib\n' "$root" > "$root/lib/pkgconfig/fakelib.pc"
  src="$(mktemp)"
  printf '#include "fakelib.h"\nint fakelib_double(int x) { return x * 2; }\n' > "$src"
  obj="$(mktemp)"
  g++ -x c++ -c "$src" -I"$root/include" -o "$obj"
  ar rcs "$root/lib/libfakelib.a" "$obj"
  rm -f "$src" "$obj"
  # --- the libs-form channel: header + archive, NO .pc (yoga's real shape) ---
  mkdir -p "$root/include/yoga"
  printf '#pragma once\nint YGNodeNew(void);\n' > "$root/include/yoga/Yoga.h"
  src="$(mktemp)"
  printf 'extern "C" {}\nint YGNodeNew(void) { return 42; }\n' > "$src"
  obj="$(mktemp)"
  g++ -x c++ -c "$src" -o "$obj"
  ar rcs "$root/lib/libyogacore.a" "$obj"
  rm -f "$src" "$obj"
  # --- the underscore-name channel: vcpkg's manual-link shape (probed on
  # the real gtest port 2026-12-11: lib/manual-link/libgtest_main.a +
  # gtest_main.pc whose libdir points there). An underscore name can never
  # be a vcpkg package, so it rides the pkg-config channel ONLY.
  mkdir -p "$root/lib/manual-link"
  src="$(mktemp)"
  printf 'int gtest_main_answer(void) { return 42; }\n' > "$src"
  obj="$(mktemp)"
  g++ -x c++ -c "$src" -o "$obj"
  ar rcs "$root/lib/manual-link/libgtest_main.a" "$obj"
  rm -f "$src" "$obj"
  printf 'prefix=${pcfiledir}/../..\nlibdir=${prefix}/lib/manual-link\nincludedir=${prefix}/include\nName: gtest_main\nDescription: fake gtest_main (manual-link shape)\nVersion: 1.18.0\nCflags: -I${includedir}\nLibs: -L${libdir} -lgtest_main\n' > "$root/lib/pkgconfig/gtest_main.pc"
done
# Real vcpkg (2026-11-30) drops a METADATA dir beside the triplet dirs:
# vcpkg_installed/vcpkg/{status,manifest-info.json,...}. NOT a triplet —
# vcpm's scan counts prefixes (include/ or lib/), not directory entries.
mkdir -p "$PWD/vcpkg_installed/vcpkg"
printf '{}\n' > "$PWD/vcpkg_installed/vcpkg/manifest-info.json"
printf 'pending\n' > "$PWD/vcpkg_installed/vcpkg/status"
exit "${SHIM_EXIT:-0}"
)SHIM";

static std::string make_shim(const std::string& dir) {
    write_file(dir + "/vcpkg", k_shim_script);
    std::error_code ec;
    // 0755: the script must be READable too — the kernel execs a shebang
    // script as `/bin/bash <script>`, and bash opens it for reading.
    fs::permissions(dir + "/vcpkg",
                    fs::perms::owner_read | fs::perms::owner_exec |
                        fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    ec);
    CHECK_MSG(!ec, "shim must be made executable: " + ec.message());
    return dir;
}

static std::string shim_env(const std::string& shim_dir,
                            const std::string& record) {
    return "SHIM_RECORD=" + record + " PATH=" + shim_dir + ":$PATH ";
}

// The poison spy: a pkg-config that fails EVERY query and records the attempt.
// A libs-form-only project must build without it ever being invoked (law 5).
static const char* k_poison_script = R"POISON(#!/bin/bash
echo "poison-pkg-config: $*" >> "${PKG_POISON_RECORD:?must be set}"
exit 1
)POISON";

static std::string make_poison(const std::string& dir) {
    write_file(dir + "/pkg-config", k_poison_script);
    std::error_code ec;
    fs::permissions(dir + "/pkg-config",
                    fs::perms::owner_read | fs::perms::owner_exec |
                        fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec,
                    ec);
    CHECK_MSG(!ec, "poison must be made executable: " + ec.message());
    return dir;
}

// ---------------------------------------------------------------------------
// fixtures
// ---------------------------------------------------------------------------

// The baseline V5 manifest: one string-form dep, one libs-form dep. Every
// schema test below mutates exactly one claim of this baseline.
static std::string deps_manifest(const std::string& deps_json) {
    return "{\"name\":\"v5-fixture\",\"deps\":" + deps_json +
           ",\"targets\":{\"probe\":{\"type\":\"app\","
           "\"src\":[\"src/probe.cpp\"]}}}";
}

// The probe TU: calls one symbol from EACH channel. Exit 0 only when both
// fabricated archives resolved, linked, and ran: YGNodeNew()==42 and
// fakelib_double(42)==84.
static const char* k_probe_cpp = R"CPP(#include <yoga/Yoga.h>
#include <fakelib.h>
#include <cstdio>
int main() {
    const int node = YGNodeNew();
    const int doubled = fakelib_double(node);
    std::printf("yoga-node=%d doubled=%d\n", node, doubled);
    return (node == 42 && doubled == 84) ? 0 : 1;
}
)CPP";

// A libs-form-only probe: the yoga channel alone, no pkg-config dep at all.
static const char* k_probe_yoga_cpp = R"CPP(#include <yoga/Yoga.h>
#include <cstdio>
int main() {
    const int node = YGNodeNew();
    std::printf("yoga-node=%d\n", node);
    return node == 42 ? 0 : 1;
}
)CPP";

// The underscore-channel probe: gtest_main_answer() comes from the
// manual-link archive via the pkg-config channel (the filtered dep), and
// fakelib_double() from the string-form .pc. Plain C++ linkage throughout
// — the real gtest's shape (mangled symbols, no extern "C"). Exit 0 proves
// BOTH channels resolved.
static const char* k_probe_underscore_cpp = R"CPP(#include <fakelib.h>
int gtest_main_answer(void);
#include <cstdio>
int main() {
    const int answer = gtest_main_answer();
    const int doubled = fakelib_double(answer);
    std::printf("answer=%d doubled=%d\n", answer, doubled);
    return (answer == 42 && doubled == 84) ? 0 : 1;
}
)CPP";

// Writes a fixture project: vcpm.json + the probe TU. Returns the root.
static std::string make_project(const std::string& deps_json,
                                const std::string& probe_cpp) {
    const std::string root = make_tmpdir();
    if (root.empty()) return root;
    write_file(root + "/vcpm.json", deps_manifest(deps_json));
    write_file(root + "/src/probe.cpp", probe_cpp);
    return root;
}

// ---------------------------------------------------------------------------
// 1. schema — the dep value shape is string OR {libs:[...]}
// ---------------------------------------------------------------------------

static void test_schema_dep_object_form() {
    // The object form validates; the model carries the names verbatim.
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"yoga\":{\"libs\":[\"yogacore\"]}}"), "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.count("yoga"), 1u);
        CHECK_EQ(vr.manifest.deps.at("yoga").libs,
                 std::vector<std::string>{"yogacore"});
        CHECK_EQ(vr.manifest.deps.at("yoga").spec, std::string(""));
    }
    // Link order is semantic: declaration order survives into the model.
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"z\":{\"libs\":[\"zed\",\"abe\",\"mid\"]}}"),
            "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("z").libs,
                 (std::vector<std::string>{"zed", "abe", "mid"}));
    }
    // The string form is untouched by the new shape (V3 law stands).
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"sdl3\":\"*\"}"), "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("sdl3").spec, std::string("*"));
        CHECK_EQ(vr.manifest.deps.at("sdl3").libs.size(), 0u);
    }
    // Both forms coexist in one deps object.
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"fakelib\":\"*\",\"yoga\":{\"libs\":[\"yogacore\"]}}"),
            "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.size(), 2u);
        CHECK_EQ(vr.manifest.deps.at("fakelib").spec, std::string("*"));
        CHECK_EQ(vr.manifest.deps.at("yoga").libs.size(), 1u);
    }
    // An empty object is the string form's twin: bare name, pkg-config channel.
    {
        auto vr = vcpm::manifest::validate(deps_manifest("{\"yoga\":{}}"),
                                           "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("yoga").spec, std::string(""));
        CHECK_EQ(vr.manifest.deps.at("yoga").libs.size(), 0u);
    }
}

static void test_schema_dep_object_form_rejections() {
    struct {
        const char* deps;
        const char* needle;
    } cases[] = {
        // Empty libs: no names to link — an edge with nothing to say.
        {"{\"yoga\":{\"libs\":[]}}", "libs"},
        // libs must be an array, not a string.
        {"{\"yoga\":{\"libs\":\"yogacore\"}}", "libs"},
        // Closed schema: unknown fields die at parse time.
        {"{\"yoga\":{\"lib\":[\"yogacore\"]}}", "unknown field"},
        // YAGNI law: a field nothing demands does not exist yet.
        {"{\"yoga\":{\"libs\":[\"yogacore\"],\"version\":\"3.2.2\"}}",
         "unknown field"},
        // Raw flags never leak into the manifest: bare names only.
        {"{\"yoga\":{\"libs\":[\"-lyogacore\"]}}", "bare library name"},
        // An empty name is not a name.
        {"{\"yoga\":{\"libs\":[\"\"]}}", "libs"},
        // Every entry must be a string.
        {"{\"yoga\":{\"libs\":[\"ok\",5]}}", "libs"},
        // Non-string dep values that are neither form: honest error.
        {"{\"yoga\":[\"yogacore\"]}", "must map"},
    };
    for (const auto& c : cases) {
        auto vr = vcpm::manifest::validate(deps_manifest(c.deps), "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, c.needle),
                  std::string("deps ") + c.deps + " must be diagnosed with \"" +
                      c.needle + "\"");
    }
}

// ---------------------------------------------------------------------------
// 2. install — the generated vcpkg.json carries every dep, libs-form bare
// ---------------------------------------------------------------------------

static void test_install_generated_manifest() {
    const std::string shim = g_tmp + "/shim-install";
    make_shim(shim);
    const std::string record = g_tmp + "/rec-install";
    const std::string root =
        make_project("{\"fakelib\":\">=1.6\",\"yoga\":{\"libs\":[\"yogacore\"]}}",
                    k_probe_cpp);

    // V13-R3: the `name@spec` wire form is dead; explicit specs resolve
    // against the version DB or degrade to bare names. This run is HERMETIC
    // (VCPKG_ROOT= empty): the ">=" spec degrades to the bare name.
    const auto r = run("VCPKG_ROOT= " + shim_env(shim, record) + g_vcpm +
                       " install " + root + "/vcpm.json");
    CHECK_EQ(r.code, 0);

    // The normalization oracle: the shim copied the generated vcpkg.json out
    // of its cwd. Hermetic degrade: every dep enters BARE.
    const auto gen =
        nlohmann::json::parse(read_file(record + "/vcpkg.json"), nullptr, false);
    CHECK(!gen.is_discarded());
    CHECK_EQ(gen["dependencies"].size(), 2u);
    bool saw_fakelib = false, saw_yoga = false;
    for (const auto& d : gen["dependencies"]) {
        const auto s = d.get<std::string>();
        if (s == "fakelib") saw_fakelib = true; // degraded, hermetically
        if (s == "yoga") saw_yoga = true;
    }
    CHECK(saw_fakelib);
    CHECK(saw_yoga);
}

static void test_install_filters_non_package_names() {
    // vcpkg's package-name law (empirical 2026-12-11: vcpkg rejects
    // "gtest_main" with "must be lowercase alphanumeric+hyphens") means an
    // underscore name can NEVER be a vcpkg package. Such a dep is
    // pkg-config-channel only: filtered from the generated vcpkg.json with
    // an honest note, yet still resolved via pkg-config at build time —
    // the shape of diesel's gtest_main need, mirrored by the shim's
    // manual-link fabrication.
    const std::string shim = g_tmp + "/shim-filter";
    make_shim(shim);
    const std::string record = g_tmp + "/rec-filter";
    const std::string root =
        make_project("{\"fakelib\":\"*\",\"gtest_main\":\"*\"}",
                    k_probe_underscore_cpp);

    const auto inst = run(shim_env(shim, record) + g_vcpm + " install " +
                       root + "/vcpm.json");
    CHECK_MSG(inst.code == 0,
              "install with an underscore-name dep must succeed: " + inst.out);
    CHECK_MSG(inst.out.find("not a valid vcpkg package name") !=
                  std::string::npos,
              "install must note the filtered dep honestly: " + inst.out);

    // The generated manifest: the valid name is in, the invalid name is out.
    const auto gen =
        nlohmann::json::parse(read_file(record + "/vcpkg.json"), nullptr, false);
    CHECK(!gen.is_discarded());
    bool saw_fakelib = false, saw_gtest_main = false;
    for (const auto& d : gen["dependencies"]) {
        const auto s = d.get<std::string>();
        if (s.find("fakelib") == 0) saw_fakelib = true;
        if (s.find("gtest_main") != std::string::npos) saw_gtest_main = true;
    }
    CHECK(saw_fakelib);
    CHECK(!saw_gtest_main);

    // The channel still resolves: pkg-config finds the manual-link archive,
    // the link succeeds, and the binary runs. Evidence, not vibes.
    const auto build = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_MSG(build.code == 0,
              "underscore-name dep must still build via pkg-config: " + build.out);
    const std::string ninja_text = read_file(root + "/.build/build.ninja");
    CHECK(ninja_text.find("-lgtest_main") != std::string::npos);
    const auto exec = run(root + "/.build/bin/probe");
    CHECK_EQ(exec.code, 0);
    CHECK(exec.out.find("answer=42") != std::string::npos);
    CHECK(exec.out.find("doubled=84") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 2b. features — vcpkg's OWN object form, mirrored not invented
// ---------------------------------------------------------------------------
//
// Probed 2026-12-13 (vcpkg 2026-11-30): the libavif port gates aom/dav1d/svt
// behind OPTIONAL features with NO default-features. A bare "libavif": "*"
// installs ZERO AV1 decoders — diesel's AvifLoaderTest died with result 15
// (AVIF_RESULT_NO_CODEC_AVAILABLE) while the system libavif, which links all
// three, decoded the same file perfectly. vcpkg's manifest format already has
// the answer: {"name": ..., "features": [...]}. We mirror it. Zero product
// knowledge: features are a vcpkg concept, and the schema carries them verbatim.

static void test_schema_features_form() {
    // The libavif shape: a dep value object carrying features only.
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"libavif\":{\"features\":[\"dav1d\"]}}"),
            "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("libavif").features,
                 std::vector<std::string>{"dav1d"});
        // Features do not mutate the other channels: bare name, no libs claim.
        CHECK_EQ(vr.manifest.deps.at("libavif").spec, std::string(""));
        CHECK_EQ(vr.manifest.deps.at("libavif").libs.size(), 0u);
    }
    // Features coexist with a libs claim: install channel gains features,
    // build channel stays synthesized. Both claims ride verbatim.
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"yoga\":{\"libs\":[\"yogacore\"],\"features\":[\"core\"]}}"),
            "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("yoga").libs,
                 std::vector<std::string>{"yogacore"});
        CHECK_EQ(vr.manifest.deps.at("yoga").features,
                 std::vector<std::string>{"core"});
    }
    // An empty features array is a legal no-op (the generator emits the bare
    // name) — unlike an empty libs claim, it is not a contradiction: there is
    // simply nothing to pass through.
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"libavif\":{\"features\":[]}}"), "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("libavif").features.size(), 0u);
    }
    // Declaration order is semantic (the same law libs link order lives by).
    {
        auto vr = vcpm::manifest::validate(
            deps_manifest("{\"x\":{\"features\":[\"zed\",\"abe\",\"mid\"]}}"),
            "vcpm.json");
        CHECK(vr.ok);
        CHECK_EQ(vr.manifest.deps.at("x").features,
                 (std::vector<std::string>{"zed", "abe", "mid"}));
    }
}

static void test_schema_features_rejections() {
    struct {
        const char* deps;
        const char* needle;
    } cases[] = {
        // features must be an array, not a string.
        {"{\"libavif\":{\"features\":\"dav1d\"}}", "features"},
        // Every entry must be a string.
        {"{\"libavif\":{\"features\":[\"dav1d\",5]}}", "features"},
        // An empty feature name is not a feature name (mirror the libs law).
        {"{\"libavif\":{\"features\":[\"\"]}}", "features"},
        // The closed-schema note now names the V23-R11 dep field list (the
        // field set grew again: spec/scope joined the V13 list — the pin
        // tracks the contract, verbatim).
        {"{\"libavif\":{\"features\":[\"dav1d\"],\"default-features\":false}}",
         "dep fields: path, git, tag, rev, registry, package, spec, scope, libs, features"},
    };
    for (const auto& c : cases) {
        auto vr = vcpm::manifest::validate(deps_manifest(c.deps), "vcpm.json");
        CHECK(!vr.ok);
        CHECK_MSG(message_contains(vr.errors, c.needle),
                  std::string("deps ") + c.deps + " must be diagnosed with \"" +
                      c.needle + "\"");
    }
}

static void test_install_features_generated_manifest() {
    // The generated vcpkg.json mirrors VCPKG'S OWN object form for features
    // deps: {"name": ..., "features": [...]}. String-form deps keep the string
    // shape; libs remain a build-time concept and never leak into vcpkg.json.
    const std::string shim = g_tmp + "/shim-features";
    make_shim(shim);
    const std::string record = g_tmp + "/rec-features";
    const std::string root = make_project(
        "{\"fakelib\":\"*\",\"libavif\":{\"features\":[\"dav1d\"]},"
        "\"yoga\":{\"libs\":[\"yogacore\"],\"features\":[\"core\"]}}",
        k_probe_cpp);

    const auto inst = run(shim_env(shim, record) + g_vcpm + " install " +
                       root + "/vcpm.json");
    CHECK_MSG(inst.code == 0, "features install must succeed: " + inst.out);

    const auto gen =
        nlohmann::json::parse(read_file(record + "/vcpkg.json"), nullptr, false);
    CHECK(!gen.is_discarded());
    CHECK_EQ(gen["dependencies"].size(), 3u);
    bool saw_fakelib_str = false, saw_libavif_obj = false, saw_yoga_obj = false;
    for (const auto& d : gen["dependencies"]) {
        if (d.is_string()) {
            if (d.get<std::string>() == "fakelib") saw_fakelib_str = true;
            continue;
        }
        if (!d.is_object()) continue;
        const auto name = d.contains("name") ? d["name"].get<std::string>()
                                             : std::string();
        if (name == "libavif") {
            saw_libavif_obj = true;
            CHECK_EQ(d["features"], nlohmann::json::array({"dav1d"}));
        }
        if (name == "yoga") {
            saw_yoga_obj = true;
            CHECK_EQ(d["features"], nlohmann::json::array({"core"}));
        }
    }
    CHECK(saw_fakelib_str);
    CHECK(saw_libavif_obj);
    CHECK(saw_yoga_obj);
}

static void test_e2e_features_are_install_channel_only() {
    // The law, proven e2e: features change what vcpkg BUILDS, never how vcpm
    // COMPILES. A features-carrying fakelib still rides the pkg-config lane;
    // the yoga libs lane is untouched. Exit 0 only when both resolved.
    const std::string shim = g_tmp + "/shim-features-e2e";
    make_shim(shim);
    const std::string record = g_tmp + "/rec-features-e2e";
    const std::string root = make_project(
        "{\"fakelib\":{\"features\":[\"dav1d\"]},"
        "\"yoga\":{\"libs\":[\"yogacore\"]}}",
        k_probe_cpp);

    const auto inst = run(shim_env(shim, record) + g_vcpm + " install " +
                          root + "/vcpm.json");
    CHECK_MSG(inst.code == 0, "features e2e install: " + inst.out);
    const auto build = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_MSG(build.code == 0, "features e2e build: " + build.out);
    const auto exec = run(root + "/.build/bin/probe");
    CHECK_EQ(exec.code, 0);
    CHECK(exec.out.find("yoga-node=42") != std::string::npos);
    CHECK(exec.out.find("doubled=84") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 3. resolution — the synthesized flags, and the channel independence law
// ---------------------------------------------------------------------------

static void test_e2e_mixed_channels() {
    // The honest proof: real compile, real link against fabricated static
    // archives, real execution. fakelib rides the real pkg-config; yoga rides
    // the synthesized vcpkg-layout channel. Exit 0 only when both resolved.
    const std::string shim = g_tmp + "/shim-mixed";
    make_shim(shim);
    const std::string record = g_tmp + "/rec-mixed";
    const std::string root =
        make_project("{\"fakelib\":\"*\",\"yoga\":{\"libs\":[\"yogacore\"]}}",
                    k_probe_cpp);

    const auto inst = run(shim_env(shim, record) + g_vcpm + " install " +
                          root + "/vcpm.json");
    CHECK_EQ(inst.code, 0);

    const auto build = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_MSG(build.code == 0, "mixed-channel build must succeed: " + build.out);

    // The synthesized flags ride the generated ninja text (evidence, not vibes).
    const std::string ninja_text = read_file(root + "/.build/build.ninja");
    CHECK(ninja_text.find("-I") != std::string::npos);
    CHECK(ninja_text.find("-lyogacore") != std::string::npos);
    CHECK(ninja_text.find("-lfakelib") != std::string::npos);

    // The binary runs: both archives resolved and linked.
    const auto exec = run(root + "/.build/bin/probe");
    CHECK_EQ(exec.code, 0);
    CHECK(exec.out.find("yoga-node=42") != std::string::npos);
    CHECK(exec.out.find("doubled=84") != std::string::npos);
}

static void test_e2e_libs_form_only_poison_proof() {
    // Law 5, enforced by a spy: a libs-form-only project builds while a
    // FAILING pkg-config sits on PATH — the channel never touches it.
    const std::string shim = g_tmp + "/shim-libsonly";
    make_shim(shim);
    const std::string poison = g_tmp + "/poison";
    make_poison(poison);
    const std::string record = g_tmp + "/rec-libsonly";
    const std::string poison_record = g_tmp + "/poison-record";
    const std::string root =
        make_project("{\"yoga\":{\"libs\":[\"yogacore\"]}}", k_probe_yoga_cpp);

    const auto inst = run(shim_env(shim, record) + g_vcpm + " install " +
                          root + "/vcpm.json");
    CHECK_EQ(inst.code, 0);

    const std::string env =
        "PKG_POISON_RECORD=" + poison_record + " PATH=" + poison + ":" +
        shim + ":$PATH ";
    const auto build = run(env + g_vcpm + " build " + root + "/vcpm.json");
    CHECK_MSG(build.code == 0,
              "libs-form-only build must not consult pkg-config: " + build.out);
    CHECK_MSG(!file_exists(poison_record),
              "poison pkg-config must never be invoked for a libs-form-only project");

    const auto exec = run(root + "/.build/bin/probe");
    CHECK_EQ(exec.code, 0);
    CHECK(exec.out.find("yoga-node=42") != std::string::npos);
}

static void test_e2e_libs_form_respects_guards() {
    // The V3 guards apply to the new form: pre-install is an honest pointer,
    // multiple triplets is an honest error, never a guess.
    const std::string shim = g_tmp + "/shim-guards";
    make_shim(shim);
    const std::string record = g_tmp + "/rec-guards";
    const std::string root =
        make_project("{\"yoga\":{\"libs\":[\"yogacore\"]}}", k_probe_yoga_cpp);

    // Pre-install: the deps guard fires.
    const auto pre = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_EQ(pre.code, 1);
    CHECK(pre.out.find("install") != std::string::npos);

    // Install refuses two triplets (the V3 law, install side): honest
    // error, never a guess.
    const auto inst = run(shim_env(shim, record) +
                          "SHIM_TRIPLETS=\"x64-linux arm64-linux\" " +
                          g_vcpm + " install " + root + "/vcpm.json");
    CHECK_EQ(inst.code, 1);
    CHECK(inst.out.find("triplet") != std::string::npos);

    // The build side refuses the same layout if it ever appeared: honest
    // error, never a guess. The fabricated prefixes must look real (a
    // triplet IS a prefix: include/ or lib/), or the scan law can't fire.
    fs::create_directories(root + "/.dependencies/installed/x64-linux/include");
    fs::create_directories(root + "/.dependencies/installed/arm64-linux/include");
    const auto multi = run(g_vcpm + " build " + root + "/vcpm.json");
    CHECK_EQ(multi.code, 1);
    CHECK(multi.out.find("triplet") != std::string::npos);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc >= 2) {
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();
    if (g_tmp.empty()) return harness::summary("test_v5_dogfood");
    // R5 containment: hermetic probe-cache home (never the real ~/.vcpm).
    setenv("VCPM_CACHE_HOME", (g_tmp + "/cache").c_str(), 1);

    test_schema_dep_object_form();
    test_schema_dep_object_form_rejections();
    test_schema_features_form();
    test_schema_features_rejections();
    test_install_generated_manifest();
    test_install_filters_non_package_names();
    test_install_features_generated_manifest();
    test_e2e_features_are_install_channel_only();
    test_e2e_mixed_channels();
    test_e2e_libs_form_only_poison_proof();
    test_e2e_libs_form_respects_guards();

    return harness::summary("test_v5_dogfood");
}