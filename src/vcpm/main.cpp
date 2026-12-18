// src/vcpm/main.cpp — the vcpm CLI.
//
// The CLI owns the origin name in diagnostics; the parser owns totality; the
// emitter owns the ninja text. Link flags come from pkg-config, not filename
// archaeology. Semantics in, flags out.
#include "vcpm/caps_cache.hpp"
#include "vcpm/cli_state.hpp"
#include "vcpm/cli_util.hpp"
#include "vcpm/resolution.hpp"
#include "vcpm/compdb.hpp"
#include "vcpm/config.hpp"
#include "vcpm/dep_graph.hpp"
#include "vcpm/export_ir.hpp"
#include "vcpm/template.hpp"
#include "vcpm/glob.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/mutators.hpp"
#include "vcpm/ninja.hpp"
#include "vcpm/hostdeps.hpp"
#include "vcpm/build.hpp"
#include "vcpm/install.hpp"
#include "vcpm/plugins.hpp"
#include "vcpm/prebuilt.hpp"
#include "vcpm/sbom_cli.hpp"
#include "vcpm/sha256.hpp"
#include "vcpm/toolchains.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

using vcpm::cli::print_diagnostics;
using vcpm::cli::read_lockfile;
using vcpm::cli::scan_triplets;

using vcpm::cli::merge_when_blocks;
using vcpm::cli::resolve_target_axis;
using vcpm::cli::probe_registry_baseline;
using vcpm::cli::resolve_external_deps;
using vcpm::cli::resolve_sdk_deps;
using vcpm::cli::plugin_orchestration;
using vcpm::cli::resolve_plugins;
using vcpm::cli::report_plugin_errors;
using vcpm::cli::resolve_registry_deps;
using vcpm::cli::resolve_git_deps;
using vcpm::cli::merge_path_deps;
using vcpm::cli::resolve_prebuilt_deps;
using vcpm::cli::env_get;
using vcpm::cli::cmd_install;
using vcpm::cli::cmd_uninstall;
using vcpm::cli::write_generated_vcpkg_manifest;
using vcpm::cli::print_preflight;
using vcpm::cli::run_preflight_cached;
using vcpm::cli::generate_project;
using vcpm::cli::run_ninja;
using vcpm::cli::run_lint_pass;

using vcpm::cli::have_command;
using vcpm::cli::captured_run;
using vcpm::cli::capture;
using vcpm::cli::capture_cmd;
using vcpm::cli::capture_stdout;
using vcpm::cli::trim;
using vcpm::cli::probe_toolchain;
using vcpm::cli::platform_id;
using vcpm::cli::probe_platform;
using vcpm::cli::target_platform_identity;
using vcpm::cli::current_platform_identity;

// The version stamp — the single source of truth every build path compiles
// from. Semver, because `--version` is the first command a user runs.
static constexpr const char* k_version = "0.15.59";

void usage(std::FILE* out) {
    std::fputs(
        "usage: vcpm [--help] [--version] <command> [args]\n"
        "\n"
        "commands:\n"
        "  validate <vcpm.json>  parse + schema-check a manifest;\n"
        "                        exits nonzero on any diagnostic\n"
        "  install [vcpm.json]   fetch + build deps into .dependencies/ via\n"
        "                        vcpkg; project-local binary cache; runs the\n"
        "                        host-prerequisite preflight (--no-preflight\n"
        "                        to skip). With --prefix <dir>: build, then\n"
        "                        stage the manifest's install block into\n"
        "                        <dir> (bin/, lib/, include/, share/) with a\n"
        "                        SHA-256 receipt; --dry-run announces only\n"
        "  uninstall [vcpm.json] remove what the receipt at\n"
        "                        <prefix>/share/<name>/.vcpm-receipt.json\n"
        "                        proves is ours (hash-verified; tampered\n"
        "                        files kept). Prefix: --prefix <dir> or\n"
        "                        VCPM_PREFIX\n"
        "  doctor [vcpm.json]    report the host prerequisites the dep graph\n"
        "                        demands; exits nonzero when one is missing\n"
        "  config [--check|--non-interactive] [vcpm.json]\n"
        "                        resolve the \"config\" block into .vcpmrc:\n"
        "                        prompts on a TTY (validating path existence\n"
        "                        before saving), NEVER blocks in CI; --check /\n"
        "                        --non-interactive preflight non-interactively\n"
        "  build [vcpm.json]     generate .build/build.ninja and run ninja\n"
        "  test [vcpm.json]      build, then run the \"test\" script\n"
        "                        (logs through tail -n 40); a non-file\n"
        "                        argument filters test binaries by stem\n"
        "  run [vcpm.json|name] build, then run the \"start\" script —\n"
        "                        or any declared script (vcpm run <name>)\n"
        "  compdb [vcpm.json]   generate .build/compile_commands.json — the\n"
        "                        LSP contract (clangd/VS Code/Neovim); --link\n"
        "                        also places a root-relative symlink\n"
        "  export <ide> --out <dir> [vcpm.json]\n"
        "                        lower the resolved graph into the canonical\n"
        "                        deterministic JSON IR (export-ir.json) and\n"
        "                        render the IDE template bundle; ide: vs2022\n"
        "                        | xcode; the bundle resolves via --template-\n"
        "                        dir <path>, then $VCPM_TEMPLATE_PATH/<ide>,\n"
        "                        then ~/.local/share/vcpm/templates/<ide>\n"
        "  sbom [--format cyclonedx|spdx] [--out <file>] [--check-licenses]\n"
        "                        [--full-closure] [vcpm.json]\n"
        "                        emit a deterministic SBOM of the resolved\n"
        "                        graph: every dep's license rides only when a\n"
        "                        source states it (the honor law); default\n"
        "                        format cyclonedx, default output stdout.\n"
        "                        --check-licenses instead runs the licensePolicy\n"
        "                        copyleft gate: a denied/unknown license dies\n"
        "                        nonzero with the provenance chain\n"
        "                        --full-closure widens the emission to the full\n"
        "                        transitive graph (the bean-counters' ask)\n"
        "  add <name>[@<spec>] [--git <url> [--tag <t>|--rev <r>]]\n"
        "                        [--path <dir> | --registry <reg> --package\n"
        "                        <pkg>] [--scope <name>|--dev] [vcpm.json]\n"
        "                        declare a dependency in vcpm.json: the\n"
        "                        licensePolicy pre-check runs BEFORE any byte\n"
        "                        lands (a denied dep dies with zero disk\n"
        "                        mutation); the rewrite preserves the\n"
        "                        manifest's formatting and key order\n"
        "  remove <name> [vcpm.json]\n"
        "                        excise a declared dep from vcpm.json — the\n"
        "                        member's comma and dangling whitespace ride\n"
        "                        out, every other byte preserved; the result\n"
        "                        re-validates before the write\n"
        "  init [--app|--lib]   scaffold vcpm.json + src/main.cpp +\n"
        "                        tests/test_smoke.cpp + .clangd in the\n"
        "                        current directory (refuses to overwrite)\n"
        "  package [--format tar.zst|zip] [--prefix <dir>] [vcpm.json]\n"
        "                        bundle the staged install tree (verified\n"
        "                        against .vcpm-receipt.json) into a release\n"
        "                        archive; --prefix or VCPM_PREFIX names it\n"
        "\n"
        "the target axis (install/build/test/run/compdb):\n"
        "  --target <triple|path>  the platform identity for \"when\" blocks;\n"
        "                        a builtin triple (x86_64-w64-mingw32,\n"
        "                        aarch64-linux-gnu, wasm32-emscripten,\n"
        "                        aarch64-apple-darwin) or a path to a\n"
        "                        closed-schema toolchain JSON. Env: VCPM_TARGET\n"
        "                        (the flag beats the env; last flag wins).\n"
        "                        Cross builds land under .build/<triple>/;\n"
        "                        install maps the profile's vcpkg_triplet to\n"
        "                        vcpkg's --triplet (\"none\" bypasses vcpkg);\n"
        "                        vcpm test routes matched binaries through the\n"
        "                        profile's \"emulator\" (cross + none = [SKIPPED])\n",
        out);
}

// --- validation -----------------------------------------------------------

int cmd_validate(int argc, char** argv) {
    if (argc < 1) {
        std::fputs("vcpm validate: missing manifest path\n", stderr);
        usage(stderr);
        return 1;
    }
    const std::string path = argv[0];
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n", path.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), path);
    if (vr.ok) return 0;
    return print_diagnostics(path, vr.errors);
}

// --- config verb ---

std::string stdin_prompt(const vcpm::manifest::config_entry& entry) {
    std::printf("%s: ", entry.prompt.c_str());
    std::fflush(stdout);
    char buf[4096];
    if (!std::fgets(buf, sizeof buf, stdin)) return ""; // EOF = decline
    std::string line = buf;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' ||
                             line.back() == ' ' || line.back() == '\t'))
        line.pop_back();
    return line;
}

int cmd_config(int argc, char** argv) {
    std::string manifest;
    bool check = false;
    bool non_interactive = false;
    for (int i = 0; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--check") {
            check = true;
        } else if (a == "--non-interactive") {
            non_interactive = true;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        } else {
            std::fprintf(stderr, "vcpm: error: unknown argument '%s'\n",
                         std::string(a).c_str());
            usage(stderr);
            return 1;
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);

    if (vr.manifest.config.empty()) {
        std::fputs("vcpm config: no config block declared — nothing to "
                   "resolve\n",
                   stdout);
        return 0;
    }

    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const std::string rc_path = (fs::path(root_s) / ".vcpmrc").string();

    // --check and --non-interactive both force the never-block path:
    // resolve_interactive never prompts under either — CI safety.
    const bool no_prompt = check || non_interactive;
    const bool tty = ::isatty(::fileno(stdin)) != 0;

    const auto r = vcpm::config::resolve_interactive(
            vr.manifest.config, rc_path, env_get, stdin_prompt, tty,
            no_prompt);
    if (!r.ok) {
        // The loader's diagnostics name the key, env var, and .vcpmrc —
        // printed verbatim, never double-prefixed.
        for (const auto& e : r.errors)
            std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());
        return 1;
    }
    for (const auto& v : r.values)
        std::printf("vcpm config: %s = %s (from %s)\n", v.key.c_str(),
                    v.value.c_str(), v.source.c_str());
    return 0;
}

// --- Doctor — the host-prerequisite report ------------------------------
//
// `vcpm doctor` answers "will this host build this manifest's dep graph?" without
// installing anything. It authors the same generated .dependencies/vcpkg.json
// install would (one channel, no drift), runs the dry-run oracle, resolves the
// graph to host capabilities, probes them, and prints the verdict. Exits nonzero
// when a prerequisite is missing, so CI can gate on it.

int cmd_doctor(int argc, char** argv) {
    std::string manifest;
    for (int i = 0; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (manifest.empty() && a != "--no-preflight") manifest = std::string(a);
    }
    if (manifest.empty()) manifest = "vcpm.json";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);

    auto merged = vr.manifest;
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    // The config keys resolve NON-INTERACTIVELY (doctor reports; it
    // does not interact — the 3-arg resolve NEVER prompts, NEVER blocks). A
    // missing required key surfaces immediately (fail-fast visibility) and
    // folds into the final exit alongside the preflight report.
    const auto cfg = vcpm::config::resolve(
            vr.manifest.config, (fs::path(root_s) / ".vcpmrc").string(),
            env_get);
    for (const auto& e : cfg.errors)
        std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());

    // The lock is read through the SAME channel install reads it —
    // one reader, no drift. A corrupt vcpm.lock fails doctor at parse time,
    // before the dry-run oracle runs. The git channel resolves before
    // the merge, so doctor inspects the graph the build path would see.
    vcpm::lockfile::model lock_model;
    if (!read_lockfile(root, lock_model)) return 1;
    std::map<std::string, vcpm::lockfile::git_pin> git_pins;
    // Registry deps forward FIRST — a vcpm-git one lowers to git-kind
    // (the clone/pin/lock/lowering machinery applies unchanged), a vcpkg-kind
    // one lowers to the vcpkg channel under its package name.
    if (!resolve_registry_deps(merged, manifest)) return 1;
    if (!resolve_git_deps(merged, manifest, root, lock_model, git_pins))
        return 1;

    // The same merge the build path runs — doctor inspects the
    // MERGED graph, so a path dep's vcpkg-channel deps are surfaced as host
    // prerequisites and no path-dep name leaks into the generated manifest.
    // The dep manifests' when-blocks fold under the same identity
    // the install path uses (one identity, every entry point).
    if (!merge_path_deps(merged, manifest, nullptr, &lock_model, &git_pins,
                         current_platform_identity(), nullptr))
        return 1;

    fs::create_directories(deps_dir, ec);
    if (!write_generated_vcpkg_manifest(merged, deps_dir, lock_model.deps)) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                      (deps_dir / "vcpkg.json").string().c_str());
        return 1;
    }

    // The dry-run oracle: cwd = .dependencies/, where the generated manifest
    // lives. This is the ONLY manifest-aware plan source
    // (--x-json does not exist for install; depend-info rejects per-port args in
    // manifest mode). A failing dry-run is an honest error, never a silent pass.
    const std::string cmd =
        "cd '" + deps_dir.string() + "' && vcpkg install --dry-run";
    const captured_run cap = capture(cmd);
    if (cap.code != 0) {
        // Surface the oracle's OWN words before our summary: vcpkg's complaint
        // is the diagnosis (e.g. the native client demands VCPKG_ROOT to find
        // the ports tree). Never swallow the why.
        if (!cap.out.empty()) std::fputs(cap.out.c_str(), stderr);
        std::fprintf(stderr,
                     "vcpm: error: the dry-run oracle failed (exit %d); cannot "
                     "inspect the host prerequisites\n",
                     cap.code);
        return 1;
    }
    const auto pm = vcpm::hostdeps::detect_package_manager();
    // Plugin sysdeps join the declared set — appended AFTER the
    // manifest-declared ones, in plugin invocation order (target-name sorted).
    // preflight_from_plan dedupes first-source-wins: a capability shared with
    // the manifest appears exactly once, wherever it came from.
    std::vector<vcpm::hostdeps::sysdep> declared =
        merged.system_dependencies;
    const auto pr = resolve_plugins(merged, root_s, {});
    if (!pr.errors.empty()) {
        report_plugin_errors(manifest, pr.errors);
        return 1;
    }
    for (const auto& plan : pr.plans)
        for (const auto& cap : plan.system_dependencies)
            declared.push_back({cap, {}}); // capability form: empty packages
    const auto report = run_preflight_cached(cap.out, pm, declared);
    return (print_preflight(report, true) || !cfg.ok) ? 1 : 0;
}

// Runs a manifest script from the project root; when `truncate_logs` is set,
// only the last 40 lines of combined output reach the user (AGENTS.md law).
int run_script(const std::string& root, const std::string& script,
               bool truncate_logs) {
    const std::string cmd = "cd '" + root + "' && " + script + " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) {
        std::fputs("vcpm: error: cannot run script\n", stderr);
        return 1;
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int status = pclose(p);
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : 1;

    if (truncate_logs) {
        std::vector<std::string> lines;
        size_t start = 0;
        while (start <= out.size()) {
            size_t nl = out.find('\n', start);
            size_t end = (nl == std::string::npos) ? out.size() : nl;
            if (end > start || nl != std::string::npos)
                lines.push_back(out.substr(start, end - start));
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        // Drop a trailing empty line from the final newline, if present.
        if (!lines.empty() && lines.back().empty()) lines.pop_back();
        if (lines.size() > 40) {
            std::printf("... (truncated: showing last 40 of %zu lines) ...\n",
                        lines.size());
            for (size_t i = lines.size() - 40; i < lines.size(); ++i)
                std::printf("%s\n", lines[i].c_str());
        } else {
            for (const auto& line : lines) std::printf("%s\n", line.c_str());
        }
    } else {
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fflush(stdout);
    }
    return code;
}

// {deps_inc}/{deps_lib} script substitution. The tokens expand to the
// RESOLVED dep flags (pkg-config --cflags/--libs, the law) BEFORE sh ever
// sees the script. Order is dep-NAME sorted (the manifest model is a
// std::map — determinism is a law, not insertion order). No deps -> the tokens
// substitute to the empty string (they vanish, they do not linger). Unknown
// {tokens} pass through untouched: vcpm substitutes exactly two tokens, no
// magic. ONE LAW, EVERY ENTRY: every script invocation rides execute()'s
// script branch, so every entry point substitutes identically.
std::string expand_script_tokens(
    const std::string& script,
    const std::map<std::string, vcpm::ninja::external_dep_flags>& ext_deps) {
    if (script.find("{deps_") == std::string::npos) return script;
    std::string inc, lib;
    for (const auto& kv : ext_deps) { // map order: dep-name sorted
        const bool has_c = !kv.second.cflags.empty();
        const bool has_l = !kv.second.libs.empty();
        if (has_c) {
            if (!inc.empty()) inc += " ";
            inc += kv.second.cflags;
        }
        if (has_l) {
            if (!lib.empty()) lib += " ";
            lib += kv.second.libs;
        }
    }
    std::string out = script;
    out = vcpm::ninja::detail::replace_all(out, "{deps_inc}", inc);
    out = vcpm::ninja::detail::replace_all(out, "{deps_lib}", lib);
    return out;
}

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

// `vcpm test` grew an argument. Three shapes, one verb:
//   vcpm test            → build all, run the "test" script (CLI contract)
//   vcpm test <file>     → <file> IS the manifest path (the contract)
//   vcpm test <pattern>  → build all, then run ONLY the test binaries whose
//                          stem contains <pattern> (case-sensitive substring).
//                          Zero matches is an error, never a silent pass.
// Selection comes from the manifest model (the emitter's test_outputs), never
// from filename archaeology on disk: a stale .build/bin/test_ghost never runs.
int execute(int argc, char** argv, const char* script_name, bool truncate_logs,
            std::vector<std::string>* test_binaries = nullptr);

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

// The pipeline: read → validate → deps guard → probe → emit → write → ninja
// → (optional) script. Returns the process exit code. `test_binaries`, when
// non-null, receives the root-relative test binary paths the plan produced
// (the manifest model, not the disk, is the source of test selection).

int execute(int argc, char** argv, const char* script_name, bool truncate_logs,
            std::vector<std::string>* test_binaries) {
    // The target axis is stripped BEFORE anything interprets argv —
    // execute's argv[0]=manifest convention must never see --target.
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    const std::string manifest = args.empty() ? "vcpm.json" : args[0];
    const auto g = generate_project(manifest);
    if (!g.ok) return 1;
    if (test_binaries) *test_binaries = g.test_outputs;

    const int rc = run_ninja(g.root_s);
    if (rc != 0) return rc;

    // The lint pass rides AFTER the build (the build is the product;
    // lint is the analysis on top). Warnings are reported, not fatal; an
    // absent clang-tidy dies honestly (the probe gate).
    if (g_lint) {
        const int lint_rc = run_lint_pass(g);
        if (lint_rc != 0) return lint_rc;
    }

    if (script_name) {
        const auto it = g.manifest.scripts.find(script_name);
        if (it == g.manifest.scripts.end()) {
            std::fprintf(stderr,
                         "vcpm: error: manifest declares no \"%s\" script",
                         script_name);
            if (!g.manifest.scripts.empty()) {
                std::fputs(" (declared:", stderr);
                for (const auto& kv : g.manifest.scripts)
                    std::fprintf(stderr, " %s", kv.first.c_str());
            }
            std::fputs("\n", stderr);
            return 1;
        }
        // {deps_inc}/{deps_lib} substitute before sh sees the script.
        return run_script(g.root_s, expand_script_tokens(it->second, g.ext_deps),
                          truncate_logs);
    }
    return 0;
}

// --- Compdb — the LSP contract on demand --------------------------------
//
// The lenient contract (same as cmd_install): the first non-flag token is the
// manifest path; --link places a root-relative symlink at the project root
// (the universal clangd/VS Code/Neovim convention; the DB FILENAME is law).
int cmd_compdb(int argc, char** argv) {
    // The axis is stripped first — --target is a known citizen
    // here, not an "unknown flag".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;
    bool link = false;
    std::string manifest;
    for (const auto& arg : args) {
        const std::string_view a = arg;
        if (a == "--link") {
            link = true;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%s'\n",
                         std::string(a).c_str());
            return 1;
        } else if (manifest.empty()) {
            manifest = std::string(a);
        }
    }
    if (manifest.empty()) manifest = "vcpm.json";

    const auto g = generate_project(manifest);
    if (!g.ok) return 1;
    // For THIS verb the DB is the product: its failure is the command's
    // failure (the honest warning already rode stderr from birth_compile_db).
    if (!g.db_ok) return 1;

    if (link) {
        const fs::path link_path = fs::path(g.root_s) / "compile_commands.json";
        const std::string target = g_build_prefix + "/compile_commands.json";
        std::error_code ec;
        // Sacred law: a REGULAR FILE in the way is an honest error, never
        // clobbered. Symlinks (including dangling ones) are vcpm's own
        // output — recreated idempotently.
        if (fs::symlink_status(link_path, ec).type() == fs::file_type::regular) {
            std::fprintf(stderr,
                         "vcpm: error: %s is a regular file; refusing to "
                         "clobber it with a symlink\n",
                         link_path.string().c_str());
            return 1;
        }
        fs::remove(link_path, ec); // no-op if absent; removes the link itself
        fs::create_symlink(target, link_path, ec);
        if (ec) {
            std::fprintf(stderr, "vcpm: error: cannot link %s -> %s: %s\n",
                         link_path.string().c_str(), target.c_str(),
                         ec.message().c_str());
            return 1;
        }
    }

    std::printf("vcpm: wrote %s (%zu entries)\n",
                (fs::path(g.root_s) / ".build" / "compile_commands.json")
                    .string()
                    .c_str(),
                g.db_entries);
    return 0;
}

// --- Export — the IDE doorway ---------------------------------------
//
// `vcpm export <ide> --out <dir>` lowers the RESOLVED graph into the
// canonical deterministic JSON IR at <dir>/export-ir.json AND renders the
// multi-file IDE bundle from it (the template engine). The closed IDE
// set: vs2022 | xcode. THE LAW: no template lives in this
// repo — bundles resolve at RUNTIME: --template-dir <path> (the bundle
// dir itself) > $VCPM_TEMPLATE_PATH/<ide> >
// ~/.local/share/vcpm/templates/<ide>; absent: the honest death naming
// every location searched (never a silent IR-only export). --out is
// REQUIRED — the bundle needs a home, and a silent default is a lie. The
// target axis is a known citizen here (the spec's own CLI example carries
// --target).

int cmd_export(int argc, char** argv) {
    // The axis is stripped first — --target is a known citizen
    // here, not an "unknown flag".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;

    std::string ide, out, template_dir;
    std::vector<std::string> positional;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--out") {
            if (i + 1 >= args.size()) {
                std::fputs("vcpm export: --out needs a directory\n", stderr);
                return 1;
            }
            out = args[++i];
        } else if (a == "--template-dir") {
            if (i + 1 >= args.size()) {
                std::fputs("vcpm export: --template-dir needs a path\n",
                           stderr);
                return 1;
            }
            template_dir = args[++i];
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%s'\n",
                         a.c_str());
            return 1;
        } else {
            positional.push_back(a);
        }
    }
    if (positional.empty()) {
        std::fputs("vcpm export: missing <ide> (built-in: vs2022, xcode)\n",
                   stderr);
        return 1;
    }
    ide = positional[0];
    if (ide != "vs2022" && ide != "xcode") {
        std::fprintf(stderr,
                     "vcpm: error: unknown IDE '%s' — built-in exporters: "
                     "vs2022, xcode\n",
                     ide.c_str());
        return 1;
    }
    if (out.empty()) {
        std::fputs("vcpm export: --out <dir> is required\n", stderr);
        return 1;
    }
    const std::string manifest =
        positional.size() > 1 ? positional[1] : "vcpm.json";

    // THE BUNDLE LAW, fail fast: resolve + load the bundle BEFORE any
    // product is written — a missing or malformed bundle dies with zero
    // side effects (no half-rendered bundles, no stray .build).
    const auto found =
        vcpm::template_engine::find_bundle(ide, template_dir);
    if (!found.ok) {
        std::fprintf(stderr, "vcpm: error: %s\n", found.searched.c_str());
        return 1;
    }
    const auto bl = vcpm::template_engine::load_bundle(found.dir);
    if (!bl.ok) {
        std::fprintf(stderr, "vcpm: error: bundle '%s': %s\n",
                     found.dir.string().c_str(), bl.error.c_str());
        return 1;
    }

    // The FULL resolution pipeline — the same one `build` rides (merges,
    // when-fold, probes): the IR is lowered from the
    // RESOLVED model, never from the raw file (the spec's own word).
    const auto g = generate_project(manifest);
    if (!g.ok) return 1;

    const platform_id plat = current_platform_identity();
    const vcpm::export_ir::platform_view pv{plat.os, plat.arch, plat.triple};
    const auto ir =
        vcpm::export_ir::lower(g.manifest, fs::path(g.root_s), pv);

    const fs::path out_dir = fs::path(out);
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (ec) {
        std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                     out.c_str(), ec.message().c_str());
        return 1;
    }
    const fs::path ir_path = out_dir / "export-ir.json";
    std::ofstream file(ir_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                     ir_path.string().c_str());
        return 1;
    }
    // THE DETERMINISM LAW, serialized: nlohmann's objects are ordered maps
    // (sorted keys) and every array is inserted in sorted order — two runs
    // are BYTE-IDENTICAL (the law, pinned by test_export).
    file << ir.dump(2) << "\n";
    file.close();
    if (!file) {
        std::fprintf(stderr, "vcpm: error: write failed for %s\n",
                     ir_path.string().c_str());
        return 1;
    }

    // THE BUNDLE RENDERING — every bundle file, in bundle.json order:
    // project-level files render against the IR ROOT; "each" files render
    // ONCE PER ITEM of the named IR array (the item is the context). The
    // output path pattern renders through the SAME engine ({{name}}.vcxproj
    // → myapp.vcxproj); intermediate directories are born on demand.
    size_t rendered = 0;
    for (const auto& bf : bl.b.files) {
        std::ifstream tf(found.dir / bf.tmpl, std::ios::binary);
        if (!tf) {
            std::fprintf(stderr, "vcpm: error: cannot read template '%s'\n",
                         (found.dir / bf.tmpl).string().c_str());
            return 1;
        }
        std::ostringstream ts;
        ts << tf.rdbuf();
        const std::string tmpl_text = ts.str();

        auto render_pair = [&](const nlohmann::json& ctx,
                               const std::string& what) -> bool {
            const auto op = vcpm::template_engine::render(ctx, bf.out);
            if (!op.ok) {
                std::fprintf(stderr,
                             "vcpm: error: output path of '%s': %s\n",
                             what.c_str(), op.error.c_str());
                return false;
            }
            const auto tr = vcpm::template_engine::render(ctx, tmpl_text);
            if (!tr.ok) {
                std::fprintf(stderr, "vcpm: error: template '%s': %s\n",
                             bf.tmpl.c_str(), tr.error.c_str());
                return false;
            }
            const fs::path dst = out_dir / op.text;
            std::error_code dec;
            fs::create_directories(dst.parent_path(), dec);
            if (dec) {
                std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                             dst.parent_path().string().c_str(),
                             dec.message().c_str());
                return false;
            }
            std::ofstream of(dst, std::ios::binary | std::ios::trunc);
            if (!of) {
                std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                             dst.string().c_str());
                return false;
            }
            of << tr.text;
            of.close();
            if (!of) {
                std::fprintf(stderr, "vcpm: error: write failed for %s\n",
                             dst.string().c_str());
                return false;
            }
            ++rendered;
            return true;
        };

        if (bf.each.empty()) {
            if (!render_pair(ir, bf.out)) return 1;
        } else {
            const nlohmann::json* arr =
                vcpm::template_engine::resolve(ir, bf.each);
            if (arr == nullptr || !arr->is_array()) {
                std::fprintf(stderr,
                             "vcpm: error: template '%s': \"each\" path"
                             " '%s' is not an array in the IR\n",
                             bf.tmpl.c_str(), bf.each.c_str());
                return 1;
            }
            for (const auto& item : *arr)
                if (!render_pair(item, bf.out)) return 1;
        }
    }
    std::printf("vcpm: wrote %s + %zu bundle file(s) (%s)\n",
                ir_path.string().c_str(), rendered, ide.c_str());
    return 0;
}

// --- Init — the zero-friction scaffold -------------------------------
//
// `vcpm init [--app|--lib]` scaffolds an idiomatic, immediately buildable
// project in the CURRENT directory: vcpm.json + src/main.cpp +
// tests/test_smoke.cpp + .clangd (CompilationDatabase: .build — the LSP
// contract; compdb rides generate_project, so the first `vcpm build` births
// it). The proof of the scaffold is the LIFECYCLE: build, run, test — all
// wired through the manifest's own scripts. THE REFUSAL LAW: the manifest is
// the project's identity — any scaffold target already present dies naming
// it, never an overwrite. --app and --lib are mutually exclusive (one shape
// per project); the default is --app.

int cmd_init(int argc, char** argv) {
    bool want_app = false, want_lib = false;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--app") {
            want_app = true;
            continue;
        }
        if (a == "--lib") {
            want_lib = true;
            continue;
        }
        std::fprintf(stderr, "vcpm init: unexpected argument \"%s\"\n",
                     a.c_str());
        return 1;
    }
    if (want_app && want_lib) {
        std::fputs("vcpm init: --app and --lib are mutually exclusive\n",
                   stderr);
        return 1;
    }
    const bool lib = want_lib;

    // THE REFUSAL LAW: never an overwrite. The manifest is the identity; the
    // sources are the content — any one of them present means a project (or
    // a collision) already lives here.
    for (const char* f :
         {"vcpm.json", "src/main.cpp", "tests/test_smoke.cpp"}) {
        std::error_code ec;
        if (fs::exists(f, ec)) {
            std::fprintf(stderr,
                         "vcpm init: refusing to overwrite %s — this "
                         "directory already looks like a project\n",
                         f);
            return 1;
        }
    }

    // The project name: the directory's OWN name (the platform's words —
    // nothing invented). JSON-string-escaped (a pathologic dir name dies in
    // the parser, not in the scaffold).
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    std::string name = ec ? std::string("vcpm-project")
                          : cwd.filename().string();
    std::string escaped;
    for (const char c : name) {
        if (c == '"' || c == '\\') escaped += '\\';
        escaped += c;
    }
    name = escaped;

    // THE SCAFFOLD. App: an app + tests target, start + test scripts. Lib:
    // a lib + a tests target that LINKS it (the in-project lib channel —
    // the array form of "deps"), a test script. Both: the smoke test
    // proves the lifecycle (app: trivially true; lib: it calls the lib).
    // The test script names .build/bin/test_smoke per the law: a test
    // target with glob src expands PER FILE — every source becomes its own
    // standalone binary named after its stem (the re-glob IS the feature).
    const std::string manifest =
        lib
            ? R"JSON({
  "name": ")JSON" + name + R"JSON(",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "lib": { "type": "lib", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"], "deps": ["lib"] }
  },
  "scripts": {
    "test": ".build/bin/test_smoke"
  }
})JSON"
            : R"JSON({
  "name": ")JSON" + name + R"JSON(",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "app": { "type": "app", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"] }
  },
  "scripts": {
    "start": ".build/bin/app",
    "test": ".build/bin/test_smoke"
  }
})JSON";
    const std::string main_cpp =
        lib
            ? std::string(
                  "// The scaffold's library: one function, no main — the\n"
                  "// smoke test calls it (the lib channel, proven).\n"
                  "int scaffold_answer() { return 42; }\n")
            : std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int main() {\n"
                  "    std::printf(\"hello from vcpm\\n\");\n"
                  "    return 0;\n"
                  "}\n");
    const std::string smoke_cpp =
        lib
            ? std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int scaffold_answer(); // declared here; defined in "
                  "src/main.cpp\n"
                  "\n"
                  "int main() {\n"
                  "    if (scaffold_answer() != 42) {\n"
                  "        std::printf(\"smoke failed: scaffold_answer() "
                  "!= 42\\n\");\n"
                  "        return 1;\n"
                  "    }\n"
                  "    std::printf(\"smoke ok\\n\");\n"
                  "    return 0;\n"
                  "}\n")
            : std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int main() {\n"
                  "    std::printf(\"smoke ok\\n\");\n"
                  "    return 0;\n"
                  "}\n");
    const std::string clangd = "CompilationDatabase: .build\n";

    struct scaffold_file {
        const char* path;
        const std::string& content;
    };
    const scaffold_file files[] = {
        {"vcpm.json", manifest},
        {"src/main.cpp", main_cpp},
        {"tests/test_smoke.cpp", smoke_cpp},
        {".clangd", clangd},
    };
    for (const auto& f : files) {
        std::error_code fec;
        fs::create_directories(fs::path(f.path).parent_path(), fec);
        std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
        out << f.content;
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm init: cannot write %s\n", f.path);
            return 1;
        }
    }
    std::printf("vcpm: scaffolded %s project \"%s\" in %s\n",
                lib ? "lib" : "app", name.c_str(), cwd.string().c_str());
    return 0;
}

// --- Package — the release archive ------------------------------------
//
// `vcpm package [--format tar.zst|zip] [--prefix <dir>] [vcpm.json]` bundles
// the STAGED install tree into a distributable archive. The receipt
// (<prefix>/share/<name>/.vcpm-receipt.json — the staging truth) is the
// manifest of record: every listed file is VERIFIED (existence + SHA-256 —
// a mismatch dies naming the file, expected AND actual) before anything is
// bundled. The receipt itself rides the archive (self-describing — the
// recipient verifies and uninstalls). THE REPRODUCIBILITY LAW (the spec's
// own word): the tar.zst channel is byte-identical across runs — sorted
// members, fixed mtime (@0), fixed ownership (0/0, numeric), deterministic
// compression. .deb awaits a deb box (the probe law — dpkg-deb decides;
// not built).

int cmd_package(int argc, char** argv) {
    std::string format = "tar.zst";
    std::string prefix;
    std::string manifest = "vcpm.json";
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--format" || a.rfind("--format=", 0) == 0) {
            if (a == "--format") {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--format' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                format = argv[++i];
            } else {
                format = a.substr(9);
            }
            continue;
        }
        if (a == "--prefix" || a.rfind("--prefix=", 0) == 0) {
            if (a == "--prefix") {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--prefix' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                prefix = argv[++i];
            } else {
                prefix = a.substr(9);
            }
            continue;
        }
        manifest = a; // the positional contract (the manifest path)
    }
    // THE CLOSED SET: an unknown format dies HERE, naming the members —
    // never a mystery archive at the end.
    if (format != "tar.zst" && format != "zip") {
        std::fprintf(stderr,
                     "vcpm: error: unknown package format \"%s\" (the closed"
                     " set: tar.zst, zip)\n",
                     format.c_str());
        return 1;
    }
    // The prefix law (the install law's own posture): the flag is intent,
    // the env is ambient, neither is a lie.
    if (prefix.empty()) {
        if (const char* env = std::getenv("VCPM_PREFIX"); env && *env)
            prefix = env;
    }
    if (prefix.empty()) {
        std::fputs("vcpm: error: no prefix given; pass --prefix <dir> or set"
                   " VCPM_PREFIX\n",
                   stderr);
        return 1;
    }

    // The manifest: the name + the version (the total parser's channel —
    // invalid JSON dies with its own file:line:col diagnostics).
    std::ifstream min(manifest, std::ios::binary);
    std::ostringstream mss;
    mss << min.rdbuf();
    const auto vr = vcpm::manifest::validate(mss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const std::string& name = vr.manifest.name;

    // THE RECEIPT — the staging truth. Absent: honest death naming the
    // path (the install-first pointer, not a mystery).
    const fs::path receipt_path =
        fs::path(prefix) / "share" / name / ".vcpm-receipt.json";
    std::error_code ec;
    if (!fs::is_regular_file(receipt_path, ec)) {
        std::fprintf(stderr,
                     "vcpm: error: no install receipt at %s; run `vcpm"
                     " install --prefix <dir>` first\n",
                     receipt_path.string().c_str());
        return 1;
    }
    std::ifstream rin(receipt_path, std::ios::binary);
    std::ostringstream rss;
    rss << rin.rdbuf();
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(rss.str());
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s is not valid JSON: %s\n",
                     receipt_path.string().c_str(), e.what());
        return 1;
    }
    if (!doc.contains("files") || !doc["files"].is_object()) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s has no \"files\" object\n",
                     receipt_path.string().c_str());
        return 1;
    }

    // VERIFY EVERY LISTED FILE (existence + SHA-256) — the receipt is the
    // manifest of record; a tampered tree dies naming the file, expected
    // AND actual (the debug gold). std::map: iteration order is the sorted
    // law, made explicit (nlohmann objects are ordered maps too — the
    // receipt was dumped sorted).
    std::map<std::string, std::string> listed;
    for (auto it = doc["files"].begin(); it != doc["files"].end(); ++it) {
        if (!it.value().is_string()) {
            std::fprintf(stderr,
                         "vcpm: error: receipt entry \"%s\" has a non-string"
                         " hash\n",
                         it.key().c_str());
            return 1;
        }
        listed[it.key()] = it.value().get<std::string>();
    }
    std::vector<std::string> files;
    for (const auto& kv : listed) {
        const fs::path f = fs::path(prefix) / kv.first;
        if (!fs::is_regular_file(f, ec)) {
            std::fprintf(stderr,
                         "vcpm: error: receipt lists \"%s\" but it is"
                         " missing under %s\n",
                         kv.first.c_str(), prefix.c_str());
            return 1;
        }
        std::ifstream fin(f, std::ios::binary);
        std::ostringstream bytes;
        bytes << fin.rdbuf();
        const std::string actual = vcpm::sha256::hex(bytes.str());
        if (actual != kv.second) {
            std::fprintf(stderr,
                         "vcpm: error: receipt hash mismatch for \"%s\""
                         " (expected %s, got %s)\n",
                         kv.first.c_str(), kv.second.c_str(),
                         actual.c_str());
            return 1;
        }
        files.push_back(kv.first);
    }
    // The receipt itself rides the archive (self-describing: the recipient
    // verifies, uninstalls, and knows what it holds).
    files.push_back(
        "share/" + name + "/.vcpm-receipt.json");
    std::sort(files.begin(), files.end());

    // The archive name: <name>[-<version>].<ext> (the version when declared
    // — the manifest's own words).
    const std::string ext = (format == "zip") ? "zip" : "tar.zst";
    const std::string archive =
        name + (vr.manifest.version.empty() ? std::string()
                                            : "-" + vr.manifest.version) +
        "." + ext;

    // THE TWO SHAPES. tar.zst: the reproducibility law baked into the
    // invocation — sorted members (--sort=name), fixed mtime (--mtime=@0),
    // fixed ownership (--owner=0 --group=0 --numeric-owner); zstd compresses
    // deterministically. zip: -X (no extra fields), sorted member list.
    std::string cmd;
    if (format == "tar.zst") {
        cmd = "tar --sort=name --mtime='@0' --owner=0 --group=0"
              " --numeric-owner -C '" +
              prefix + "' -cf -";
        for (const auto& f : files) cmd += " '" + f + "'";
        // zstd -f: re-packaging OVERWRITES (a release archive is a build
        // artifact — idempotent by law; zstd's default refuses, and the
        // refusal once made a reproducibility check pass by accident).
        cmd += " | zstd -q -f -o '" + archive + "'";
    } else {
        // zip against an existing archive UPDATES it (stale entries persist
        // — an idempotence lie): the fresh-archive law, rm -f first (a
        // release archive is a build artifact, like every ninja output).
        cmd = "rm -f '" + fs::absolute(archive, ec).string() +
              "' && cd '" + prefix + "' && zip -q -X '" +
              fs::absolute(archive, ec).string() + "'";
        for (const auto& f : files) cmd += " '" + f + "'";
    }
    std::string out;
    if (capture_cmd(cmd, out) != 0) {
        std::fprintf(stderr, "vcpm: error: packaging failed:\n%s\n",
                     out.c_str());
        return 1;
    }
    std::printf("vcpm: packaged %zu files to %s\n", files.size(),
                archive.c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    // --system-deps — the distro-mode switch, stripped BEFORE verb
    // dispatch (the target axis's strip-first law, one octave up): every
    // verb that generates a build graph rides ONE law. owned/kept OUTLIVE
    // the strip: argv points into owned for the whole of main.
    std::vector<std::string> owned;
    owned.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        std::string a(argv[i]);
        if (a == "--system-deps") {
            g_system_deps = true;
            continue;
        }
        if (a == "--respect-env") {
            g_respect_env = true;
            continue;
        }
        if (a == "--offline") {
            g_offline = true;
            continue;
        }
        if (a == "--sanitize" || a.rfind("--sanitize=", 0) == 0) {
            std::string v;
            if (a.rfind("--sanitize=", 0) == 0) {
                v = a.substr(11);
            } else {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--sanitize' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                v = argv[++i];
            }
            if (v.empty()) {
                std::fputs("vcpm: error: flag '--sanitize' requires a"
                           " value\n",
                           stderr);
                return 1;
            }
            // THE CLOSED SET, validated at strip time: the spec's own words
            // (asan|ubsan|tsan). An unknown member dies HERE, naming it —
            // never a mystery flag surfacing at link time.
            size_t pos = 0;
            bool ok = true;
            while (pos <= v.size()) {
                const size_t comma = v.find(',', pos);
                const std::string member =
                    v.substr(pos, comma == std::string::npos
                                      ? std::string::npos
                                      : comma - pos);
                if (member != "asan" && member != "ubsan" &&
                    member != "tsan") {
                    std::fprintf(stderr,
                                 "vcpm: error: unknown sanitizer \"%s\" (the"
                                 " closed set: asan, ubsan, tsan)\n",
                                 member.c_str());
                    ok = false;
                    break;
                }
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
            if (!ok) return 1;
            g_sanitize = v;
            continue;
        }
        // The per-invocation build flags — boolean, no value (the
        // --respect-env / --offline shape). Stripped HERE, before verb
        // dispatch: every verb that generates a graph rides ONE law.
        if (a == "--lto") {
            g_lto = true;
            continue;
        }
        if (a == "--coverage") {
            g_coverage = true;
            continue;
        }
        if (a == "--lint") {
            g_lint = true;
            continue;
        }
        if (a == "--vendor-dir" || a.rfind("--vendor-dir=", 0) == 0) {
            std::string v;
            if (a.rfind("--vendor-dir=", 0) == 0) {
                v = a.substr(13);
            } else {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--vendor-dir' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                v = argv[++i];
            }
            if (v.empty()) {
                std::fputs("vcpm: error: flag '--vendor-dir' requires a"
                           " value\n",
                           stderr);
                return 1;
            }
            g_vendor_dir = v;
            continue;
        }
        owned.push_back(std::move(a));
    }
    // The pairing law — a vendor dir means NOTHING online (the
    // online channel ignores it, and a silent ignore is a lie). --offline
    // alone IS legal (vcpm test --offline): the death names the pairing
    // only when a git dep actually needs a vendored source.
    if (!g_vendor_dir.empty() && !g_offline) {
        std::fputs("vcpm: error: flag '--vendor-dir' needs '--offline'\n",
                   stderr);
        return 1;
    }
    // The AMBIENT TWIN — VCPM_DISTRO_MODE=1 is the switch without
    // the flag: sandboxed buildds cannot rewrite argv, but they own the env.
    if (const char* dm = std::getenv("VCPM_DISTRO_MODE");
        dm != nullptr && std::string(dm) == "1")
        g_respect_env = true;
    std::vector<char*> kept;
    kept.reserve(owned.size());
    for (auto& a : owned) kept.push_back(a.data());
    argc = static_cast<int>(kept.size());
    argv = kept.data();
    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    const std::string_view verb = argv[1];
    if (verb == "--help" || verb == "-h") {
        usage(stdout);
        return 0;
    }
    if (verb == "--version") {
        std::printf("vcpm %s\n", k_version);
        return 0;
    }
    if (verb == "init") return cmd_init(argc - 2, argv + 2);
    if (verb == "package") return cmd_package(argc - 2, argv + 2);
    if (verb == "validate") return cmd_validate(argc - 2, argv + 2);
    if (verb == "install") return cmd_install(argc - 2, argv + 2);
    if (verb == "uninstall") return cmd_uninstall(argc - 2, argv + 2);
    if (verb == "doctor") return cmd_doctor(argc - 2, argv + 2);
    if (verb == "config") return cmd_config(argc - 2, argv + 2);
    if (verb == "compdb") return cmd_compdb(argc - 2, argv + 2);
    if (verb == "export") return cmd_export(argc - 2, argv + 2);
    if (verb == "sbom") return vcpm::cli::cmd_sbom(argc - 2, argv + 2);
    if (verb == "add") return vcpm::cli::cmd_add(argc - 2, argv + 2);
    if (verb == "remove") return vcpm::cli::cmd_remove(argc - 2, argv + 2);
    // The hidden easter-egg verb — never rides usage() until someone
    // goes looking (that is the egg's whole job).
    if (verb == "colors") return cmd_colors(argc - 2, argv + 2);
    if (verb == "build") return execute(argc - 2, argv + 2, nullptr, false);
    if (verb == "test") return cmd_test(argc - 2, argv + 2);
    if (verb == "run") {
        // The disambiguation law (same rule as `vcpm test`): a file
        // argument IS the manifest path; a non-file argument is a script
        // NAME — `vcpm run <name>` runs any declared script (npm's `npm run`
        // lineage). Built-in verbs always win over same-named scripts; this
        // is the universal escape hatch that reaches every declared one.
        const int rargc = argc - 2;
        char** rargv = argv + 2;
        if (rargc >= 1) {
            std::error_code ec;
            if (!fs::is_regular_file(rargv[0], ec))
                return execute(0, nullptr, rargv[0], false);
        }
        return execute(rargc, rargv, "start", false);
    }
    std::fprintf(stderr, "vcpm: unknown command '%s'\n", argv[1]);
    usage(stderr);
    return 1;
}