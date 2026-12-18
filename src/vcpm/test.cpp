// src/vcpm/test.cpp — the test organ: `vcpm test` and the colors easter egg.
#include "vcpm/test.hpp"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "vcpm/cli_state.hpp"
#include "vcpm/cli_util.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/resolution.hpp"
#include "vcpm/run.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {
namespace {

// The host's own words — the triple the NATIVE path
// carries: probe_toolchain's compiler, asked for its -dumpmachine. "" =
// unprobeable, fail-closed: every axis build is then cross (honesty over
// hope — an unprovable native claim never runs binaries by default).
static std::string host_triple() {
    bool found = false;
    const auto tc = probe_toolchain(found);
    if (!found || tc.cxx.empty()) return "";
    std::string out;
    if (capture_cmd("'" + tc.cxx + "' -dumpmachine", out) != 0) return "";
    return trim(out);
}

// --- The favoriteColor palette — the easter egg's product data -----------
//
// favoriteColor is exempt from the
// sprawl law BY NAME; this table is its display-side vocabulary. Product
// DATA, not product knowledge: names map to ANSI SGR parameters (the basic
// 8 + 256-color extensions). THE LOOKUP LAW: case-insensitive; an unknown
// name resolves to NOTHING — the honest shrug, never a guess.
struct palette_entry {
    const char* name;
    const char* sgr; // the SGR parameter string ("31", "38;5;208", ...)
};

static const palette_entry k_palette[] = {
    {"black", "30"},           {"red", "31"},
    {"green", "32"},           {"yellow", "33"},
    {"blue", "34"},            {"magenta", "35"},
    {"cyan", "36"},            {"white", "37"},
    {"orange", "38;5;208"},    {"purple", "38;5;129"},
    {"pink", "38;5;218"},      {"gold", "38;5;220"},
    {"silver", "38;5;250"},    {"teal", "38;5;30"},
    {"chartreuse", "38;5;118"}, {"crimson", "38;5;161"},
};

// Case-insensitive palette lookup. Returns the entry (a pointer INTO the
// array — callers compare with `==` for the spotlight) or nullptr.
static const palette_entry* resolve_palette_entry(const std::string& name) {
    std::string lower;
    lower.reserve(name.size());
    for (char c : name)
        lower +=
            static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const auto& e : k_palette)
        if (lower == e.name) return &e;
    return nullptr;
}

// The manifest's favorite color, read from cwd's vcpm.json (read-only,
// cheap; the build pipeline has already proved it parses — a parse failure
// here is impossible by construction, and the plain lanes ride anyway).
// Empty = undeclared or unreadable: every caller treats empty as "no egg".
static std::string cwd_favorite_color() {
    std::ifstream in("vcpm.json", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    if (text.empty()) return std::string();
    auto vr = vcpm::manifest::validate(text, "vcpm.json");
    return vr.ok ? vr.manifest.favorite_color : std::string();
}

} // namespace

// `vcpm colors` — the hidden verb (the easter egg's second use; the
// documentation keeps its question marks ON PURPOSE).
// THE TOTALITY LAW: this verb never dies on a missing favorite — no
// manifest, no color, unknown color: the palette prints, the honest note
// rides, the rainbow is complete without you. An explicit path naming a
// missing file IS an honest death (the explicit demand is honored or it
// dies — the house law). Hidden: never rides usage() (the egg stays an
// egg until someone goes looking).
int cmd_colors(int argc, char** argv) {
    std::string manifest_path = "vcpm.json";
    const bool explicit_path = argc >= 1;
    if (explicit_path) manifest_path = argv[0];
    std::error_code ec;
    if (explicit_path && !fs::is_regular_file(manifest_path, ec)) {
        std::fprintf(stderr, "vcpm: error: no vcpm.json at %s\n",
                     manifest_path.c_str());
        return 1;
    }
    std::ifstream in(manifest_path, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    bool have_manifest = false;
    std::string favorite;
    if (!text.empty()) {
        auto vr = vcpm::manifest::validate(text, manifest_path.c_str());
        if (vr.ok) {
            have_manifest = true;
            favorite = vr.manifest.favorite_color;
        }
    }
    const palette_entry* fav =
        favorite.empty() ? nullptr : resolve_palette_entry(favorite);
    std::printf("vcpm colors -- the known palette:\n");
    for (const auto& e : k_palette) {
        std::printf("  %-12s \x1b[%sm", e.name, e.sgr);
        // The swatch: six UTF-8 blocks, hex-escaped (no locale surprises).
        std::printf("\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88"
                    "\xe2\x96\x88\xe2\x96\x88\x1b[0m");
        if (fav == &e) std::printf("  <-- this project's favorite");
        std::printf("\n");
    }
    if (!have_manifest || favorite.empty()) {
        std::printf("vcpm: no favorite color declared -- the rainbow is "
                    "complete without you\n");
    } else if (!fav) {
        std::printf("vcpm: favorite color \"%s\" is not in the known "
                    "palette -- the rainbow shrugs\n",
                    favorite.c_str());
    }
    return 0;
}

// `vcpm test` grew an argument. Three shapes, one verb:
//   vcpm test            → build all, run the "test" script (CLI contract)
//   vcpm test <file>     → <file> IS the manifest path (the contract)
//   vcpm test <pattern>  → build all, then run ONLY the test binaries whose
//                          stem contains <pattern> (case-sensitive substring).
//                          Zero matches is an error, never a silent pass.
// Selection comes from the manifest model (the emitter's test_outputs), never
// from filename archaeology on disk: a stale .build/bin/test_ghost never runs.
int cmd_test(int argc, char** argv) {
    // The axis is stripped FIRST — the same law execute/install/
    // compdb ride. The pattern path's execute(0, nullptr, ...) call used to
    // be flag-blind: --target died there as "no test binaries match".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    if (args.empty()) return execute(0, argv, "test", true); // bare: script path
    std::error_code ec;
    if (fs::is_regular_file(args[0], ec)) {
        // A file argument = manifest path: forward the STRIPPED args (execute
        // re-resolves — idempotent: the flag is gone, the env form is stable).
        std::vector<char*> cargv;
        cargv.reserve(args.size());
        for (auto& s : args) cargv.push_back(const_cast<char*>(s.c_str()));
        return execute(static_cast<int>(cargv.size()), cargv.data(), "test",
                       true);
    }
    // Pattern path: the manifest is vcpm.json in the cwd; build everything
    // (incremental, cheap via ninja), then run only the declared test binaries
    // whose stem matches the pattern. Each binary's output rides the same
    // tail-40 discipline the script path uses.
    std::vector<std::string> test_outputs;
    const int rc = execute(0, nullptr, nullptr, false, &test_outputs);
    if (rc != 0) return rc;
    const std::string pattern = args[0];
    // THE EMULATOR LAW + THE SKIP LAW. The profile's word is the
    // law: a declared "emulator" routes every matched binary through it
    // (the emulator string is shell — its arguments ride word-split, the
    // same truth every vcpm script rides); a CROSS target (the profile's
    // triple ≠ the host's own words) with NO emulator cannot run on the
    // host and reports the skip cleanly — the build already happened
    // (execute above ran ninja); selection is moot when nothing may run.
    std::string launch;
    if (g_target_axis && !g_target.emulator.empty())
        launch = g_target.emulator + " ";
    else if (g_target_axis && g_target.triple != host_triple()) {
        std::printf("vcpm: [SKIPPED: cross-target without emulator]\n");
        return 0;
    }
    std::vector<std::string> matched;
    for (const auto& out : test_outputs)
        if (fs::path(out).stem().string().find(pattern) != std::string::npos)
            matched.push_back(out);
    if (matched.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: no test binaries match \"%s\" (the manifest "
                     "declares %zu test binary(ies); selection is manifest-"
                     "driven, never filename archaeology)\n",
                     pattern.c_str(), test_outputs.size());
        return 1;
    }
    std::sort(matched.begin(), matched.end());
    int failures = 0;
    for (const auto& bin : matched)
        if (run_script(".", launch + bin, true) != 0) ++failures;
    if (failures != 0) {
        std::fprintf(stderr, "vcpm: error: %zu of %zu test binaries failed\n",
                     static_cast<size_t>(failures), matched.size());
        return 1;
    }
    // THE VICTORY LAP — the easter egg's first use (?). The success
    // line announces the aggregation; on a real TTY it wears the project's
    // favorite color. THE TTY GATE LAW: piped output NEVER carries escape
    // bytes (the tests ride pipes; byte-identity is sacred). No favorite,
    // no palette match, or no TTY: the plain line rides anyway — the
    // victory lap is a FEATURE, not an egg-only line.
    const std::string victory =
        "vcpm: " + std::to_string(matched.size()) + " test " +
        (matched.size() == 1 ? "binary" : "binaries") + " passed";
    const std::string favorite = cwd_favorite_color();
    const palette_entry* fav =
        favorite.empty() ? nullptr : resolve_palette_entry(favorite);
    if (fav && ::isatty(::fileno(stdout)) != 0)
        std::printf("\x1b[%sm%s\x1b[0m\n", fav->sgr, victory.c_str());
    else
        std::printf("%s\n", victory.c_str());
    return 0;
}

}  // namespace vcpm::cli
