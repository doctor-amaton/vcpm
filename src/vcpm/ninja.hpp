// src/vcpm/ninja.hpp — the emitter: PURE FUNCTION manifest → build.ninja.
//
// Every dimension of the generated text traces to a manifest field or a
// toolchain probe. No product knowledge: app/lib/test/custom are four generic
// primitives; this file knows ninja, not shaders.
//
// Layout contract (pinned by tests/test_ninja.cpp):
//   <build_dir>/obj/<target>/<source-path-with-.o>  one object per source
//   <build_dir>/bin/<name>                          app/test executables
//   <build_dir>/bin/lib<name>.a | lib<name>.so       lib targets
// Build_dir is a parameter — ".build" natively, ".build/<triple>"
// under the target axis, so native and cross caches never clobber.
//   build all: phony ...                            default edge, sorted
//
// The header-tracking law is baked into rule cxx: -MMD -MF $out.d,
// deps = gcc, depfile = $out.d. Generated files are never hand-edited; this
// function is the only source of truth for .build/build.ninja.
#pragma once

#include "vcpm/glob.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/plugins.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace vcpm::ninja {

namespace fs = std::filesystem;

struct toolchain {
    std::string family; // "gcc" | "clang" | "msvc"
    // The C channel — .c sources ride THIS (extension-based compiler
    // selection). Empty = rule cc borrows
    // cxx (cl.exe compiles C natively; a cc-only profile already made
    // cxx = cc — the documented fallback, the probe stays honest).
    std::string cc;
    std::string cxx; // compiler command (e.g. g++, clang++, cl.exe)
    std::string ar;  // archiver command (e.g. ar, lib.exe)
    // The TARGET toolchain's own flags — appended LAST to the
    // compile/link command lines (target-specific augments semantics; the
    // append order is the documented law). Empty for the native probe.
    std::vector<std::string> cflags;
    std::vector<std::string> ldflags;
};

struct result {
    bool ok = false;
    std::string text;                // the build.ninja contents, iff ok
    std::vector<std::string> errors; // human diagnostics, empty iff ok
    // Root-relative paths of every test binary the plan produced (one per
    // expanded file for glob-src test targets; one per target otherwise). The
    // CLI's `vcpm test <pattern>` filters THESE, never the disk: selection is
    // manifest-driven, never filename archaeology.
    std::vector<std::string> test_outputs;
};

// One entry per top-level vcpkg dep, resolved through pkg-config at
// generation time (main.cpp owns the resolution; the emitter embeds verbatim).
// Semantics in, flags out: the manifest declares meaning; pkg-config answers.
struct external_dep_flags {
    std::string cflags; // pkg-config --cflags, trimmed
    std::string libs;   // pkg-config --libs, trimmed
};

namespace detail {

// --- semantic flag translation: meaning in, flags out -----------------------
//
// This table is the ONLY place raw compiler flags exist in vcpm. The manifest
// declares meaning (std/warnings/optimize); the emitter translates. Raw flags
// never leak into vcpm.json: one manifest reads the same on GCC and MSVC.

inline std::string std_flag(const manifest::model& m, const toolchain& tc) {
    if (tc.family == "msvc")
        return m.std_value.empty() ? "/std:c++20" : "/std:" + m.std_value;
    return m.std_value.empty() ? "-std=c++20" : "-std=" + m.std_value;
}

inline std::string warnings_flag(const manifest::model& m, const toolchain& tc) {
    if (!m.warnings) return "";
    return tc.family == "msvc" ? "/W4" : "-Wall -Wextra";
}

// The flag for ONE optimization level — the per-target channel and the
// global channel share this single translation (semantics in, flags out; one
// table, two callers). level < 0 = absent (the toolchain's default stands).
inline std::string opt_flag_for_level(int level, const toolchain& tc) {
    if (level < 0) return "";
    if (tc.family == "msvc")
        return level >= 2 ? "/O2" : (level == 1 ? "/O1" : "/Od");
    return "-O" + std::to_string(level);
}

inline std::string optimize_flag(const manifest::model& m, const toolchain& tc) {
    return opt_flag_for_level(m.optimize, tc);
}

// THE EXPORT MAP'S JURISDICTION — one table, two callers (the
// emitter's solink wiring and main.cpp's content-diff writer): the map's
// extension per the ACTIVE platform. The msvc branch is plumbing for the
// future msvc toolchain (no msvc box to probe on this machine — the same
// documented gap the pkg-config flag shapes ride); "apple" in the triple
// is the Mach-O discriminator (family alone cannot tell Linux clang from
// Apple clang — the triple is the honest word).
inline std::string export_map_ext(const toolchain& tc,
                                  const std::string& triple) {
    if (tc.family == "msvc") return ".def";
    if (triple.find("apple") != std::string::npos) return ".exp";
    return ".ver";
}

// The link flag that CONSUMES the map (semantics in, flags out —
// the manifest declares the allowlist, the emitter translates it into the
// platform's own vocabulary). Comma form, no space: ninja's grammar keeps
// the flag one token.
inline std::string export_map_flag(const toolchain& tc,
                                   const std::string& triple,
                                   const std::string& path) {
    if (tc.family == "msvc") return "/DEF:" + path;
    if (triple.find("apple") != std::string::npos)
        return "-Wl,-exported_symbols_list," + path;
    return "-Wl,--version-script," + path;
}

// The profile translates MEANING to flags: debug→-O0 -g, release→-O3
// -DNDEBUG, relwithdebinfo→-O2 -g, size→-Os. The msvc branch is plumbing
// for a future msvc toolchain (no msvc box to probe on this machine — the
// same documented gap the pkg-config flag shapes ride). profile and optimize
// are mutually exclusive at parse, so the
// emitter never has to arbitrate between them.
inline std::string profile_flag(const manifest::model& m, const toolchain& tc) {
    if (m.profile.empty()) return ""; // absent: no profile flags
    if (tc.family == "msvc") {
        if (m.profile == "debug") return "/Od /Zi";
        if (m.profile == "release") return "/O2 /DNDEBUG";
        if (m.profile == "relwithdebinfo") return "/O2 /Zi";
        return "/O1"; // size
    }
    if (m.profile == "debug") return "-O0 -g";
    if (m.profile == "release") return "-O3 -DNDEBUG";
    if (m.profile == "relwithdebinfo") return "-O2 -g";
    return "-Os"; // size
}

// --- glob expansion: pattern → sorted concrete files ------------------------
//
// THE law lives in vcpm/glob.hpp — one implementation shared by the core and
// the bundled plugins, so pattern semantics can never diverge between built-in
// and plugin targets. Re-exported here under the detail:: spelling the
// emitter already uses.

using vcpm::glob::glob_expand;
using vcpm::glob::has_magic;

// "src/mathlib/add.cpp" → "<build_dir>/obj/mathlib/src/mathlib/add.o"
// Build_dir is the caller's law (".build" | ".build/<triple>");
// the emitter joins, never invents.
inline std::string object_path(const std::string& target_name,
                               const std::string& source_rel,
                               const std::string& build_dir) {
    fs::path p(source_rel);
    fs::path obj = fs::path(build_dir + "/obj") / target_name /
                   p.parent_path() / (p.stem().string() + ".o");
    return obj.generic_string();
}

inline std::string join(const std::vector<std::string>& parts) {
    std::string s;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) s += " ";
        s += parts[i];
    }
    return s;
}

// The module interface NAME — scan `export module <ident>` from the
// source (TOTAL: an unreadable file or a missing declaration falls back to
// the source stem; the compiler is the honest judge for malformed input —
// the emitter never throws). The name drives clang's explicit -fmodule-file
// mapping; GCC's gcm.cache lookup is implicit (probed: the .gcm is named by
// the MODULE NAME, not the source stem — so the scan is load-bearing for
// clang, a convenience for gcc).
inline std::string module_name(const fs::path& root,
                               const std::string& source) {
    std::ifstream in(root / source, std::ios::binary);
    if (in) {
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        const std::string key = "export module";
        const std::size_t pos0 = text.find(key);
        if (pos0 != std::string::npos) {
            std::size_t pos = pos0 + key.size();
            while (pos < text.size() &&
                   std::isspace(static_cast<unsigned char>(text[pos])))
                ++pos;
            std::string name;
            while (pos < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[pos])) ||
                    text[pos] == '_' || text[pos] == ':' ||
                    text[pos] == '.' || text[pos] == '-')) {
                name += text[pos];
                ++pos;
            }
            if (!name.empty()) return name;
        }
    }
    return fs::path(source).stem().string();
}

// --- Custom-target plumbing ------------------------------------------------
//
// A custom target's `cmd` is a USER command template. The emitter's only job is
// honest translation: escape the user's literal `$` so ninja does not eat shell
// variables, then substitute the three placeholders into real ninja references.
// Semantics in, flags out — the manifest declares {{in}}/{{out}}/{{stem}}; the
// emitter turns them into $in/$out/$vcpm_stem. Raw ninja never leaks into the
// manifest, and raw shell never leaks unescaped.

inline std::string replace_all(std::string s, const std::string& from,
                               const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

// The stem of a path: "shaders/a.vert" → "a". fs::path::stem drops the
// extension; each-mode edges are keyed by it.
inline std::string stem_of(const std::string& path) {
    return fs::path(path).stem().string();
}

// Translate a user command template into a ninja rule command:
//   1. escape every literal `$` → `$$` (ninja hands the shell a single `$`)
//   2. substitute {{in}}→$in, {{out}}→$out, {{stem}}→$vcpm_stem
//   3. an unknown {{...}} is an error naming the placeholder; {{stem}} outside
//      each mode is an error (batch mode has no per-edge stem to speak of).
// Placeholder substitution runs AFTER escaping, so the inserted $in/$out stay
// real ninja references while the user's own `$1` survives as `$` in the shell.
inline std::string translate_cmd(const std::string& user_cmd, bool each_mode,
                                 const std::string& tgt_name,
                                 std::vector<std::string>& errs) {
    std::string escaped;
    escaped.reserve(user_cmd.size());
    for (char c : user_cmd) {
        if (c == '$') escaped += "$$";
        else escaped += c;
    }
    std::string out;
    size_t i = 0;
    while (i < escaped.size()) {
        if (escaped.compare(i, 2, "{{") == 0) {
            const auto close = escaped.find("}}", i + 2);
            if (close == std::string::npos) {
                errs.push_back("target \"" + tgt_name +
                                "\": unterminated \"{{\" in cmd");
                break;
            }
            const std::string name = escaped.substr(i + 2, close - (i + 2));
            if (name == "in")
                out += "$in";
            else if (name == "out")
                out += "$out";
            else if (name == "stem") {
                if (!each_mode)
                    errs.push_back("target \"" + tgt_name +
                                    "\": {{stem}} is only meaningful in each mode"
                                    " (templated outputs); batch mode has no stem");
                out += "$vcpm_stem";
            } else {
                errs.push_back("target \"" + tgt_name +
                                "\": unknown placeholder \"{{" + name +
                                "}}\" in cmd");
            }
            i = close + 2;
        } else {
            out += escaped[i];
            ++i;
        }
    }
    return out;
}

// THE DEP CLOSURE — every lib target reachable from the seed deps, in LINK
// ORDER: dependents BEFORE dependencies (the linker scans left-to-right; a
// member pulled from an archive is resolved only by archives scanned AFTER
// it), each target exactly once (the diamond lowers once). This is the same
// law the ambient path-dep merger proves (resolution.cpp's topological
// Kahn) — here it governs SAME-PROJECT lib→lib target deps, which the old
// "libs consume nothing" law made impossible. Deterministic: Kahn over the
// reachable subgraph, the seeds' declared order as the tiebreak. `has_cycle`
// (optional) is set when the lib graph is cyclic — unsatisfiable, and it
// dies here at generation with a name, not as a ninja link mystery.
inline std::vector<std::string> dep_closure(
    const std::vector<manifest::target>& targets,
    const std::vector<std::string>& seeds, bool* has_cycle = nullptr) {
    std::map<std::string, const manifest::target*> by_name;
    for (const auto& t : targets) by_name[t.name] = &t;

    // BFS discovery from the seeds — the deterministic tiebreak order. A
    // cycle cannot loop this: every node is claimed by `seen` exactly once.
    std::vector<std::string> discovery;
    std::map<std::string, int> disc_idx;
    std::set<std::string> seen;
    std::vector<std::string> queue(seeds.begin(), seeds.end());
    for (size_t qi = 0; qi < queue.size(); ++qi) {
        const std::string& name = queue[qi];
        if (!seen.insert(name).second) continue;
        const auto it = by_name.find(name);
        if (it == by_name.end() || it->second->type != "lib") continue;
        disc_idx[name] = static_cast<int>(discovery.size());
        discovery.push_back(name);
        for (const auto& d : it->second->deps) queue.push_back(d);
    }

    // Edges + in-degree over the closure (A -> B reads "A depends on B").
    std::map<std::string, std::vector<std::string>> edges;
    std::map<std::string, int> in_degree;
    for (const auto& name : discovery) in_degree[name] = 0;
    for (const auto& name : discovery) {
        for (const auto& d : by_name[name]->deps) {
            const auto in = in_degree.find(d);
            if (in == in_degree.end()) continue; // not in the closure
            edges[name].push_back(d);
            in->second++;
        }
    }

    // Kahn: process by discovery order (the deterministic tiebreak).
    std::vector<std::string> ordered;
    std::set<std::string> done;
    while (ordered.size() < discovery.size()) {
        std::string best;
        int best_idx = -1;
        for (const auto& name : discovery) {
            if (done.count(name) || in_degree[name] > 0) continue;
            const int idx = disc_idx[name];
            if (best.empty() || idx < best_idx) {
                best = name;
                best_idx = idx;
            }
        }
        if (best.empty()) {
            if (has_cycle) *has_cycle = true;
            for (const auto& name : discovery) // cycle backstop
                if (!done.count(name)) ordered.push_back(name);
            break;
        }
        done.insert(best);
        ordered.push_back(best);
        for (const auto& q : edges[best]) --in_degree[q];
    }
    return ordered;
}

} // namespace detail

// The one and only way build.ninja comes to exist. Deterministic: same input →
// same bytes (the tests diff the text). Never throws; failures are values.
// `origin` is the manifest path cited in the generated provenance comment —
// generated files explain themselves.
inline result emit(const manifest::model& m, const toolchain& tc,
                   const fs::path& root,
                   const std::map<std::string, external_dep_flags>& ext_deps = {},
                   const std::string& origin = "vcpm.json",
                   const std::vector<plugins::plugin_plan>& plugin_plans = {},
                   const std::string& build_dir = ".build",
                   const std::string& nasm_format = "",
                   const std::string& triple = "") {
    result r;
    std::vector<std::string> errs;
    const bool msvc = tc.family == "msvc";
    // The Mach-O discriminator — the same honest word the export map rides
    // (family alone cannot tell Linux clang from Apple clang; the triple is
    // the platform's own answer).
    const bool apple = triple.find("apple") != std::string::npos;

    // --- plan: expand every target's sources/inputs; fail loudly ------------
    // Compiled targets (app/lib/test) plan via src globs → sources → one output.
    // Custom targets plan via cmd/inputs/outputs. The SHAPE speaks: outputs
    // containing {{stem}} are templates → each mode (one edge per input,
    // positionally paired by stem); literal outputs → batch mode (one edge, all
    // inputs packed). There is no mode field to set.
    struct custom_edge {
        std::vector<std::string> inputs;  // this edge's $in
        std::vector<std::string> outputs; // this edge's $out
        std::string stem;                 // vcpm_stem value (each mode)
    };
    struct plan {
        const manifest::target* tgt;
        std::vector<std::string> sources; // compiled sources, sorted
        std::vector<std::string> modules; // Module interfaces, sorted
        std::string output;                // compiled single output; empty custom
        std::vector<std::string> inputs;   // custom: expanded concrete inputs
        std::vector<custom_edge> edges;    // custom: the edges to emit
        std::string rule_cmd;               // custom: translated cmd
        bool each_mode = false;
        bool cmd_uses_stem = false;
    };
    std::vector<plan> plans; // model order: targets sorted by name
    // name → concrete output paths. The order-only source of truth for `after`
    // and the membership source for `build all`.
    std::map<std::string, std::vector<std::string>> target_outputs;
    // Collision law: output path → claimant target names. Per-file test
    // expansion can put two claims on one binary (two sources sharing a stem,
    // or an expanded stem colliding with a target-named binary). Two claims is
    // a generation-time error, not a ninja mystery.
    std::map<std::string, std::vector<std::string>> output_claimants;
    // THE GENERATED-SOURCE LAW — a compile target may name a custom
    // target's LITERAL output as a source. The file does not exist at
    // generation time (clean checkout); the DECLARED output is the
    // contract, and ninja wires the regular input edge (ordering AND
    // freshness, one edge — the depfile law intact). Collected BEFORE
    // the main walk: a compile target may be declared before its codegen
    // (declaration order is irrelevant, the law holds). Templated
    // outputs ({{stem}}) are not concrete here — a generated source is
    // always a literal path; the zero-match law stands for everything
    // else.
    std::set<std::string> declared_generated;
    for (const auto& tgt : m.targets) {
        if (tgt.type != "custom") continue;
        for (const auto& o : tgt.outputs)
            if (!detail::has_magic(o) && o.find("{{") == std::string::npos)
                declared_generated.insert(o);
    }
    for (const auto& tgt : m.targets) {
        plan p{&tgt, {}, {}, {}, {}, {}, {}, false, false};
        // Plugin-type targets take NO built-in planning path — the plan is
        // the plugin's validated response. target_outputs still keys them, so
        // `after` wiring, the collision scan, and `all` see them exactly like
        // compiled targets (law 5: AFTER IS UNIVERSAL).
        if (!vcpm::manifest::detail::is_target_type(tgt.type)) {
            const plugins::plugin_plan* pp = nullptr;
            for (const auto& plan : plugin_plans)
                if (plan.target_name == tgt.name) {
                    pp = &plan;
                    break;
                }
            if (!pp) {
                errs.push_back("target \"" + tgt.name + "\": type \"" +
                               tgt.type +
                               "\" is a plugin type, but no plugin response was produced");
                continue;
            }
            std::vector<std::string> outs = pp->exported_outputs;
            for (const auto& e : pp->edges)
                for (const auto& o : e.outputs) outs.push_back(o);
            std::sort(outs.begin(), outs.end());
            outs.erase(std::unique(outs.begin(), outs.end()), outs.end());
            target_outputs[tgt.name] = std::move(outs);
            for (const auto& o : target_outputs[tgt.name])
                output_claimants[o].push_back(tgt.name);
            continue;
        }
        if (tgt.type == "custom") {
            // Inputs: magic patterns expand at generation time (zero-match is an
            // error naming the pattern — the law, extended to custom); literal
            // paths pass through with NO existence requirement, because they may
            // be generated by another target and ninja wires that dep edge.
            for (const auto& pattern : tgt.inputs) {
                if (detail::has_magic(pattern)) {
                    std::vector<std::string> found =
                        detail::glob_expand(root, pattern);
                    if (found.empty()) {
                        errs.push_back("target \"" + tgt.name +
                                        "\": no input files match \"" + pattern +
                                        "\"");
                        continue;
                    }
                    p.inputs.insert(p.inputs.end(), found.begin(), found.end());
                } else {
                    p.inputs.push_back(pattern);
                }
            }
            std::sort(p.inputs.begin(), p.inputs.end());
            p.inputs.erase(std::unique(p.inputs.begin(), p.inputs.end()),
                          p.inputs.end());
            // Mode detection: count {{stem}} output templates. All-or-nothing;
            // a mix is an error, not a guess.
            size_t tmpl_count = 0;
            for (const auto& o : tgt.outputs)
                if (o.find("{{stem}}") != std::string::npos) ++tmpl_count;
            if (tmpl_count != 0 && tmpl_count != tgt.outputs.size()) {
                errs.push_back("target \"" + tgt.name +
                                "\": outputs mix {{stem}} templates with literal"
                                " paths (a target is one mode, not both)");
                plans.push_back(std::move(p));
                continue;
            }
            p.each_mode = tmpl_count != 0;
            p.cmd_uses_stem = tgt.cmd.find("{{stem}}") != std::string::npos;
            if (p.each_mode && p.inputs.empty()) {
                errs.push_back("target \"" + tgt.name +
                                "\": each-mode (templated outputs) requires at"
                                " least one input; a silently empty target is the"
                                " bug class this law exists to kill");
            }
            p.rule_cmd = detail::translate_cmd(tgt.cmd, p.each_mode, tgt.name,
                                               errs);
            if (p.each_mode) {
                // one edge per input, positionally paired by stem
                for (const auto& in : p.inputs) {
                    custom_edge e;
                    e.inputs.push_back(in);
                    e.stem = detail::stem_of(in);
                    for (const auto& o : tgt.outputs)
                        e.outputs.push_back(
                            detail::replace_all(o, "{{stem}}", e.stem));
                    p.edges.push_back(std::move(e));
                }
            } else {
                // batch: one edge, all inputs packed into $in
                custom_edge e;
                e.inputs = p.inputs;
                for (const auto& o : tgt.outputs) e.outputs.push_back(o);
                p.edges.push_back(std::move(e));
            }
            std::vector<std::string>& outs = target_outputs[tgt.name];
            for (const auto& e : p.edges)
                for (const auto& o : e.outputs) outs.push_back(o);
            plans.push_back(std::move(p));
            continue;
        }
        for (const auto& pattern : tgt.src) {
            std::vector<std::string> found =
                detail::glob_expand(root, pattern);
            if (found.empty()) {
                // THE GENERATED-SOURCE LAW: a magic-free src entry naming
                // a declared custom target's output is a generated source —
                // the file exists by build time, and ninja wires the regular
                // input edge (ordering AND freshness, one edge). The
                // zero-match law stands for every other pattern.
                if (!detail::has_magic(pattern) &&
                    declared_generated.count(pattern)) {
                    p.sources.push_back(pattern);
                    continue;
                }
                errs.push_back("target \"" + tgt.name +
                                 "\": no source files match \"" + pattern + "\"");
                continue;
            }
            p.sources.insert(p.sources.end(), found.begin(), found.end());
        }
        if (tgt.src.empty())
            errs.push_back("target \"" + tgt.name + "\" declares no sources");
        // Lib→lib deps are LEGAL (the layered-project law): a lib's compile
        // edge rides its deps' PUBLIC include dirs, and the app/test that
        // links it rides the transitive closure in topological order. The
        // lib graph must be acyclic — the DAG check below dies on a cycle.
        std::sort(p.sources.begin(), p.sources.end());
        p.sources.erase(std::unique(p.sources.begin(), p.sources.end()),
                        p.sources.end());
        // THE ASM CHANNEL'S HONEST DEATHS — at generation time,
        // never a ninja mystery: msvc has no GAS; unity batches C++
        // translation units (an asm source is not one); a modules target is
        // depfile-free (the .S channel's depfile law NEEDS the depfile).
        bool has_asm_src = false;
        for (const auto& s : p.sources) {
            const std::string ext = fs::path(s).extension().string();
            if (ext == ".s" || ext == ".S" || ext == ".asm") {
                has_asm_src = true;
                break;
            }
        }
        if (has_asm_src) {
            if (msvc)
                errs.push_back("target \"" + tgt.name +
                               "\": assembly sources require the gcc/clang"
                               " family (the GAS channels have no msvc shape"
                               " yet)");
            if (tgt.unity > 0)
                errs.push_back("target \"" + tgt.name +
                               "\": unity batching compiles C++ translation"
                               " units; asm sources ride per-source edges —"
                               " drop \"unity\"");
            if (!tgt.modules.empty())
                errs.push_back("target \"" + tgt.name +
                               "\": asm sources ride the depfile channel; a"
                               " modules target is depfile-free");
        }
        // THE MODULES CHANNEL — interfaces ride the SAME glob
        // channel as src (same expansion, same determinism: sorted, deduped).
        // An empty modules array is FINE (no interfaces — not an error, unlike
        // src); a DECLARED pattern that matches nothing dies naming it (the
        // src law: a glob that finds nothing is a manifest lie, not a no-op).
        for (const auto& pattern : tgt.modules) {
            std::vector<std::string> found =
                detail::glob_expand(root, pattern);
            if (found.empty()) {
                errs.push_back("target \"" + tgt.name +
                                 "\": no module files match \"" + pattern +
                                 "\"");
                continue;
            }
            p.modules.insert(p.modules.end(), found.begin(), found.end());
        }
        std::sort(p.modules.begin(), p.modules.end());
        p.modules.erase(std::unique(p.modules.begin(), p.modules.end()),
                        p.modules.end());
        // Law: test-suite glob discovery. A "test" target whose src carries
        // glob magic in ANY entry expands PER FILE: every matched source becomes
        // its own standalone binary named after the file stem, inheriting the
        // target's deps/includeDirs/std/warnings/optimize/after. Adding a test
        // file is zero manifest edits — the re-glob is the feature. Magic-free
        // src keeps the single binary named after the target (explicit
        // multi-file suites remain supported); app/lib targets never expand.
        bool per_file = false;
        if (tgt.type == "test")
            for (const auto& pattern : tgt.src)
                if (detail::has_magic(pattern)) {
                    per_file = true;
                    break;
                }
        if (per_file) {
            std::vector<std::string> outs;
            for (const auto& source : p.sources) {
                plan q{&tgt, {source}, p.modules, build_dir + "/bin/" +
                                      detail::stem_of(source),
                      {}, {}, {}, false, false};
                output_claimants[q.output].push_back(tgt.name);
                r.test_outputs.push_back(q.output);
                outs.push_back(q.output);
                plans.push_back(std::move(q));
            }
            std::sort(outs.begin(), outs.end());
            outs.erase(std::unique(outs.begin(), outs.end()), outs.end());
            target_outputs[tgt.name] = std::move(outs);
            continue;
        }
        if (tgt.type == "lib") {
            // THE VERSIONED SHARED LIB — a declared sharedVersion names the
            // REAL file (lib<name>.so.X.Y.Z); the symlink chain (.so.N +
            // .so) rides as separate edges below (the distro law: no distro
            // accepts an unversioned .so). Unversioned: the historic .so
            // law stands, byte for byte.
            std::string ext = ".a";
            if (tgt.linkage == "shared")
                ext = tgt.shared_version.empty()
                          ? ".so"
                          : ".so." + tgt.shared_version;
            p.output = build_dir + "/bin/lib" + tgt.name + ext;
        } else
            p.output = build_dir + "/bin/" + tgt.name;
        target_outputs[tgt.name] = {p.output};
        if (tgt.type == "lib" && tgt.linkage == "shared" &&
            !tgt.shared_version.empty()) {
            // The symlink chain is part of the product: `all` (built from
            // target_outputs) must pull it, or a versioned lib with no
            // consumer would stage links that were never laid.
            target_outputs[tgt.name].push_back(
                build_dir + "/bin/" + vcpm::manifest::detail::shared_soname(tgt));
            target_outputs[tgt.name].push_back(
                build_dir + "/bin/lib" + tgt.name + ".so");
        }
        output_claimants[p.output].push_back(tgt.name);
        if (tgt.type == "test") r.test_outputs.push_back(p.output);
        plans.push_back(std::move(p));
    }
    // Collision law: two sources claiming one output binary die here, with
    // the output path named — not as a ninja "multiple output" mystery.
    for (const auto& kv : output_claimants) {
        if (kv.second.size() < 2) continue;
        std::vector<std::string> names = kv.second;
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        std::string quoted;
        for (size_t i = 0; i < names.size(); ++i) {
            if (i) quoted += ", ";
            quoted += "\"" + names[i] + "\"";
        }
        errs.push_back("output \"" + kv.first +
                       "\" is claimed more than once (targets " + quoted + ")");
    }
    // Law 4: the rule namespace is SHARED. Cross-plan dedup/conflict dies
    // here, at generation time — a conflicting duplicate is a diagnostic, not
    // a ninja mystery.
    std::vector<plugins::plugin_rule> merged_rules;
    if (!plugin_plans.empty()) {
        std::vector<std::string> rule_errs;
        merged_rules = plugins::merge_rules(plugin_plans, rule_errs);
        errs.insert(errs.end(), rule_errs.begin(), rule_errs.end());
    }
    // THE LIB GRAPH IS A DAG — a lib→lib dep cycle is unsatisfiable (the
    // link order would be undefined); it dies here at generation with a
    // name, not as a ninja link mystery. Only lib targets can sit in a
    // cycle: deps must name lib targets, so app/test are pure sinks.
    {
        bool cycle = false;
        for (const auto& tgt : m.targets) {
            if (tgt.type != "lib" || tgt.deps.empty()) continue;
            detail::dep_closure(m.targets, tgt.deps, &cycle);
            if (cycle) break;
        }
        if (cycle)
            errs.push_back("lib target dependency cycle — the lib graph must "
                           "be acyclic; break the cycle or the link order is "
                           "undefined");
    }
    // THE FRAMEWORKS CHANNEL'S JURISDICTION — frameworks are an Apple-platform
    // link concept (-framework); msvc has no equivalent. An msvc target
    // carrying them dies HERE, naming the target (the nasm-on-non-x86
    // precedent: honest death, never a silent drop). The when-fold ran
    // before emit, so a block keyed on another platform never reaches this
    // check — only a declaration that genuinely rides msvc does.
    if (msvc) {
        for (const auto& tgt : m.targets) {
            if (!tgt.frameworks.empty())
                errs.push_back("target \"" + tgt.name +
                               "\": frameworks is an Apple-platform link"
                               " concept — msvc has no equivalent; gate the"
                               " block on os");
        }
    }
    if (!errs.empty()) {
        r.errors = std::move(errs);
        return r;
    }

    // --- the text ----------------------------------------------------------
    std::string& text = r.text;
    text += "# generated by vcpm — DO NOT EDIT\n";
    text += "# regenerate: vcpm build (this file is an output, never an input)\n";
    text += "# project: " + m.name + "\n";
    text += "# manifest: " + origin + "\n";
    text += "\n";

    const std::string std_f = detail::std_flag(m, tc);
    const std::string warn_f = detail::warnings_flag(m, tc);
    // The profile and optimize are mutually exclusive at parse —
    // the emitter picks the channel that is live, never both.
    const std::string opt_f = m.profile.empty()
                                  ? detail::optimize_flag(m, tc)
                                  : detail::profile_flag(m, tc);

    // External (vcpkg) dep flags, resolved by main.cpp through pkg-config
    // and baked in verbatim. std::map iterates sorted by dep name, so the
    // bake order is deterministic. GCC family only: -I/-L/-l is a gcc-world
    // dialect; the MSVC branch is a documented gap (pkg-config flag shapes
    // don't translate; that conversation happens when MSVC gets real legs).
    std::vector<std::string> ext_cflags_parts, ext_libs_parts;
    if (!msvc) {
        for (const auto& kv : ext_deps) {
            if (!kv.second.cflags.empty())
                ext_cflags_parts.push_back(kv.second.cflags);
            if (!kv.second.libs.empty())
                ext_libs_parts.push_back(kv.second.libs);
        }
    }
    const std::string ext_cppflags = detail::join(ext_cflags_parts);
    const std::string ext_libs = detail::join(ext_libs_parts);

    // rule cxx — the depfile invariant is baked in, not hoped for.
    text += "rule cxx\n";
    {
        std::string cmd = tc.cxx + " $cppflags";
        if (!warn_f.empty()) cmd += " " + warn_f;
        cmd += " " + std_f;
        // The target toolchain's own cflags ride LAST — target-
        // specific augments semantics; the order is the documented law.
        if (!tc.cflags.empty()) cmd += " " + detail::join(tc.cflags);
        if (msvc)
            cmd += " /showIncludes /c $in /Fo$out";
        else
            cmd += " -MMD -MF $out.d -c $in -o $out";
        text += "  command = " + cmd + "\n";
        text += "  description = CXX $out\n";
        if (msvc)
            text += "  deps = msvc\n";
        else {
            text += "  depfile = $out.d\n";
            text += "  deps = gcc\n";
        }
    }
    text += "\n";

    // Rule cc — THE C CHANNEL. IDENTICAL to rule cxx EXCEPT: it rides
    // tc.cc (the C compiler) and carries NO std_f — the manifest's std is a
    // C++ standard (-std=c++20 / /std:c++20) and must NEVER poison a C TU
    // (gcc's C dialect is the compiler's own default; a "cStd" field lands
    // only if a failing test ever demands one — schema sprawl is the product
    // killer). warn_f rides; the optimization level rides cppflags (the rule
    // no longer bakes opt_f, so the per-target channel reaches C TUs
    // too: -O is language-blind). The depfile invariant rides intact
    // (-MMD -MF, deps = gcc).
    text += "rule cc\n";
    {
        const std::string cc_cmd = tc.cc.empty() ? tc.cxx : tc.cc;
        std::string cmd = cc_cmd + " $cppflags";
        if (!warn_f.empty()) cmd += " " + warn_f;
        if (!tc.cflags.empty()) cmd += " " + detail::join(tc.cflags);
        if (msvc)
            cmd += " /showIncludes /c $in /Fo$out"; // cl.exe compiles .c as C
        else
            cmd += " -MMD -MF $out.d -c $in -o $out";
        text += "  command = " + cmd + "\n";
        text += "  description = CC $out\n";
        if (msvc)
            text += "  deps = msvc\n";
        else {
            text += "  depfile = $out.d\n";
            text += "  deps = gcc\n";
        }
    }
    text += "\n";

    // Rule cxx_mod — the MODULE-CHANNEL compile rule. IDENTICAL to
    // rule cxx EXCEPT it carries NO depfile. The probed reason: GCC/clang's
    // -MMD depfile for module code carries syntax that breaks ninja's
    // `deps = gcc` parser — the .gcm/.pcm appears as BOTH a target and an
    // input ("inputs may not also have inputs"), plus a `foo.c++-module`
    // phony pseudo-target and a `CXX_IMPORTS +=` make-variable line. So the
    // module edges compile WITHOUT -MMD: freshness rides the DECLARED inputs
    // (the source itself, the interface objects on importer edges, and the
    // pch header when the target has one — the interface object is the
    // importer's freshness oracle: ninja rebuilds the importer when it is
    // newer). The rule compiles $srcs, NOT $in: the declared extras (the
    // interface objects, the pch header) ride the edge for freshness +
    // ordering but never reach the command line — a .o or a header passed
    // to the compiler is a warning at best and a fatal error at worst
    // (clang treats both as extra TUs). The honest gap: a module TU's
    // #included PROJECT headers are not depfile-tracked on this channel (a
    // proper module-graph mechanism would replace this).
    text += "rule cxx_mod\n";
    {
        std::string cmd = tc.cxx + " $cppflags";
        if (!warn_f.empty()) cmd += " " + warn_f;
        cmd += " " + std_f;
        if (!tc.cflags.empty()) cmd += " " + detail::join(tc.cflags);
        if (msvc)
            cmd += " /showIncludes /c $in /Fo$out";
        else
            cmd += " -c $srcs -o $out"; // NO -MMD -MF: see above.
        text += "  command = " + cmd + "\n";
        text += "  description = CXX $out\n";
        // NO deps/depfile — the module depfile's syntax breaks ninja's gcc
        // parser (probed). Freshness rides the declared inputs.
    }
    text += "\n";

    // Rule cxx_pch — the PCH-CHANNEL compile rule. IDENTICAL to rule cxx
    // EXCEPT it compiles $srcs, not $in. A pch target's C++ edges carry the
    // ORIGINAL header as a declared input — the freshness oracle: ninja
    // rebuilds the object when the header is newer. $srcs keeps that header
    // (and any depfile-discovered header) off the command line: the compiler
    // must not receive it (.hpp/.hxx are fatal there, .gch warns). The
    // staged copy + .gch ride order-only for ORDERING (they must exist
    // before the -include resolves) — order-only alone never triggers an
    // mtime rebuild, which is why the declared header is the oracle.
    if (!msvc) {
        text += "rule cxx_pch\n";
        {
            std::string cmd = tc.cxx + " $cppflags";
            if (!warn_f.empty()) cmd += " " + warn_f;
            cmd += " " + std_f;
            if (!tc.cflags.empty()) cmd += " " + detail::join(tc.cflags);
            cmd += " -MMD -MF $out.d -c $srcs -o $out";
            text += "  command = " + cmd + "\n";
            text += "  description = CXX $out\n";
            text += "  depfile = $out.d\n";
            text += "  deps = gcc\n";
        }
        text += "\n";
    }

    // THE GAS CHANNELS' rules. rule as: PURE assembly — the C++
    // driver's `-x assembler` (gcc/clang accept it through any of their
    // drivers); NO preprocessor means NO -I/-D (meaningless) and NO depfile
    // (the assembler reads no included files — a depfile would track ghosts).
    // rule as_cpp: PREPROCESSED assembly — `-x assembler-with-cpp` runs the
    // C preprocessor (the generated config + the project's -I/-D ride),
    // and the depfile invariant is baked in (-MMD -MF, deps = gcc): #include
    // edits trigger incremental REASSEMBLY — the whole point of the channel.
    // msvc: the rules are NOT emitted at all — the GAS channels have no
    // msvc shape (cl.exe has no GAS), asm sources die honestly at the
    // source, and dead rule text carrying gcc depfile flags would break
    // the msvc text law (the v2 gate's own words).
    if (!msvc) {
        text += "rule as\n";
        {
            std::string cmd =
                tc.cxx + " -c -x assembler $cppflags $in -o $out";
            text += "  command = " + cmd + "\n";
            text += "  description = AS $out\n";
        }
        text += "\n";
        text += "rule as_cpp\n";
        {
            std::string cmd = tc.cxx +
                              " -c -x assembler-with-cpp $cppflags -MMD -MF"
                              " $out.d $in -o $out";
            text += "  command = " + cmd + "\n";
            text += "  description = CPP AS $out\n";
            text += "  depfile = $out.d\n";
            text += "  deps = gcc\n";
        }
        text += "\n";
        // Rule nasm — the .asm channel. The format rides a PER-EDGE
        // variable ($nasm_format): the target's "nasmFormat" override wins,
        // the inferred triple format (main.cpp's probe) is the fallback —
        // one rule, per-edge vocabulary. The depfile is nasm's OWN (-MD:
        // Makefile format — but it names the MAIN FILE ALONE; %include is
        // NOT tracked (probed, nasm 2.16.01): the .inc freshness rides the
        // edge's DECLARED regular inputs, and the command assembles
        // $nasm_src (the per-edge main source) so those inputs never ride
        // nasm's command line), parsed by
        // ninja's gcc deps law. Same msvc exclusion as the GAS rules (no
        // GAS, no nasm under cl.exe; the text law: no gcc depfile flags
        // there).
        text += "rule nasm\n";
        {
            std::string cmd =
                "nasm -f $nasm_format $nasm_includes -MD $out.d $nasm_src -o $out";
            text += "  command = " + cmd + "\n";
            text += "  description = NASM $out\n";
            text += "  depfile = $out.d\n";
            text += "  deps = gcc\n";
        }
        text += "\n";
    }

    // THE PCH CHANNEL's rules. rule pch compiles the staged header
    // into a .gch (the semantic flags ride — the .gch must match the
    // consumer's vocabulary); rule copy stages the header beside it. The
    // probed discovery law: -include resolves the header FIRST, and the .gch
    // is honored only beside the RESOLVED header — so the .gch is compiled
    // FROM the staged copy (path-consistent with -include), and an -I-staged
    // .gch never fights a resolvable original.
    text += "rule pch\n";
    {
        std::string cmd = tc.cxx;
        if (!warn_f.empty()) cmd += " " + warn_f;
        cmd += " " + std_f + " " + opt_f;
        if (!tc.cflags.empty()) cmd += " " + detail::join(tc.cflags);
        cmd += " -x c++-header -o $out $in";
        text += "  command = " + cmd + "\n";
        text += "  description = PCH $out\n\n";
    }
    text += "rule copy\n";
    text += "  command = cp $in $out\n";
    text += "  description = COPY $out\n\n";

    // Rule unity — generates a batch's translation unit: one
    // #include line per source. The inputs are ROOT-relative (ninja
    // resolves them from its own cwd); the include CONTENT is relative to
    // the generated file's directory via the per-edge `unity_up` variable
    // (quoted includes resolve from the including file's dir — two different
    // resolutions, one edge variable bridges them). $$f: the ninja escape
    // for the shell's loop variable.
    text += "rule unity\n";
    text += "  command = rm -f $out && for f in $in; do printf '#include \"%s\"\\n' \"$unity_up$$f\" >> $out; done\n";
    text += "  description = UNITY $out\n\n";

    text += "rule ar\n";
    text += "  command = " + tc.ar +
            (msvc ? " /nologo /out:$out $in" : " rcs $out $in") + "\n";
    text += "  description = AR $out\n\n";
    // The staleness law: -l flags are invisible strings to ninja — the
    // freshness graph cannot see .dependencies archives, so a replaced
    // archive ships silently stale (libSDL3.a grew the
    // SDL_GPU vulkan backend, the binary kept the old one, "no work to do"
    // was a lie). The gcc-family link commands ask the linker to trace every
    // file it opens (-Wl,-t — GNU ld ground truth, not filename archaeology),
    // synthesize a make depfile from the trace, and declare it, so a replaced
    // .dependencies archive forces a relink. msvc keeps its own command:
    // link.exe has no equivalent trace flag — divergence, documented not hidden.
    //
    // THE ld64 DIALECT — -Wl,-t traces ARCHIVE MEMBERS (libfoo.a(bar.o)):
    // hundreds per link, none of them real paths, and ninja holds every such
    // edge dirty forever (the eternal-relink class: every build re-runs the
    // whole link chain). The apple branch folds each member back to its
    // archive — the swap law rides the archive itself — and dedupes: the
    // depfile names real files only.
    const std::string trace_suffix =
        msvc ? std::string()
             : apple ? std::string(
                          " -Wl,-t 1>$out.trace"
                          " && { printf '%s: ' \"$out\";"
                          " sed 's/\\.a(\\([^)]*\\))/.a/g' $out.trace"
                          " | sort -u | tr '\\n' ' ';"
                          " printf '\\n'; } > $out.link.d && rm -f $out.trace")
                     : std::string(
                          " -Wl,-t 1>$out.trace"
                          " && { printf '%s: ' \"$out\"; tr '\\n' ' ' < $out.trace;"
                          " printf '\\n'; } > $out.link.d && rm -f $out.trace");
    const std::string link_depfile_var =
        msvc ? std::string() : std::string("  depfile = $out.link.d\n");
    // The profile's ldflags ride after $ldflags, before the trace
    // suffix (shell structure preserved — the suffix is the last word).
    const std::string profile_ldflags =
        tc.ldflags.empty() ? std::string() : " " + detail::join(tc.ldflags);
    text += "rule link\n";
    text += "  command = " + tc.cxx +
            (msvc ? " /nologo /Fe:$out $in $ldflags" + profile_ldflags
                  : " -o $out $in $ldflags" + profile_ldflags + trace_suffix) +
            "\n";
    text += link_depfile_var;
    text += "  description = LINK $out\n\n";
    text += "rule solink\n";
    // The msvc branch joins $ldflags — the msvc solink edge ALREADY
    // carried `ldflags =` (systemLibs, the outermost law) but the rule dropped it
    // silently: the /DEF: export map (and the system libs before it) would
    // never reach link.exe. The msvc LINK rule above has always ridden
    // $ldflags; solink now obeys the same law (no silent drops).
    text += "  command = " + tc.cxx +
            (msvc ? " /nologo /LD /Fe:$out $in $ldflags" + profile_ldflags
                  : " -shared -o $out $in $ldflags" + profile_ldflags +
                        trace_suffix) +
            "\n";
    text += link_depfile_var;
    text += "  description = SOLINK $out\n\n";

    // THE SYMLINK RULE — emitted only when a versioned shared lib exists
    // (no dead rules). The law: RELATIVE targets (the relocatability law —
    // the whole bin/ tree moves without breaking); the per-edge `linkrel`
    // variable carries the basename (ninja expands $in as a full path, but
    // a symlink's target resolves relative to the LINK's directory).
    bool any_versioned_shared = false;
    for (const auto& t : m.targets)
        if (t.type == "lib" && t.linkage == "shared" &&
            !t.shared_version.empty())
            any_versioned_shared = true;
    if (any_versioned_shared) {
        text += "rule symlink\n";
        text += "  command = ln -sfn $linkrel $out\n";
        text += "  description = SYMLINK $out\n\n";
    }

    // Plugin rules — provenance comments name the plugin and the target.
    // Defined BEFORE any edge that uses them: ninja is single-pass, rules must
    // precede use. Cross-plan dedup/conflict is already settled (merge_rules).
    for (const auto& rule : merged_rules) {
        text += "# plugin \"" + rule.plugin + "\" rule \"" + rule.name +
                "\" (target \"" + rule.target + "\")\n";
        text += "rule " + rule.name + "\n";
        text += "  command = " + rule.command + "\n";
        if (!rule.description.empty())
            text += "  description = " + rule.description + "\n";
        text += "\n";
    }

    // --- per-target edges ----------------------------------------------------
    // RPATH translation (semantics in, flags out): when the install
    // block declares a shared lib target, staged apps live in bin/ beside
    // lib/ — so every app that links a shared dep earns a second rpath,
    // $ORIGIN/../lib, ON TOP of the build-tree's $ORIGIN. No install block
    // → the build-tree law stands unchanged ($ORIGIN only).
    bool ships_shared = false;
    for (const auto& iname : m.install_targets) {
        const auto found = std::find_if(
            m.targets.begin(), m.targets.end(),
            [&](const manifest::target& t) { return t.name == iname; });
        if (found != m.targets.end() && found->linkage == "shared") {
            ships_shared = true;
            break;
        }
    }
    // cppflags per target: own include_dirs + own public_include_dirs (CMake
    // PUBLIC semantics: a target sees its own public dirs) + each declared
    // dep's public_include_dirs, in declared order. Deterministic.
    // The module interface edges are emitted ONCE per target — a
    // per-file test target expands into N plans sharing one tgt.name, and the
    // interface object is per-target (object_path keys on tgt.name), so the
    // first plan emits the edge and the rest ride it (order-only + link).
    std::set<std::string> emitted_mod_targets;
    for (const auto& p : plans) {
        const manifest::target& tgt = *p.tgt;

        // The `after` law: order-only deps from the named targets' concrete
        // outputs, applied to EVERY edge of this target (ordering, not content).
        std::vector<std::string> after_oo;
        for (const auto& after_name : tgt.after) {
            const auto it = target_outputs.find(after_name);
            if (it != target_outputs.end())
                for (const auto& o : it->second) after_oo.push_back(o);
        }
        std::sort(after_oo.begin(), after_oo.end());
        after_oo.erase(std::unique(after_oo.begin(), after_oo.end()),
                       after_oo.end());
        const std::string after_oo_str =
            after_oo.empty() ? std::string() : " || " + detail::join(after_oo);

        if (tgt.type == "custom") {
            // Provenance: generated files explain themselves.
            text += "# custom target \"" + tgt.name + "\" from " + origin + "\n";
            text += "rule custom_" + tgt.name + "\n";
            text += "  command = " + p.rule_cmd + "\n";
            text += "  description = CUSTOM $out\n\n";
            for (const auto& e : p.edges) {
                text += "build " + detail::join(e.outputs) + ": custom_" +
                        tgt.name + " " + detail::join(e.inputs);
                if (!after_oo.empty()) text += " || " + detail::join(after_oo);
                text += "\n";
                if (p.cmd_uses_stem && p.each_mode)
                    text += "  vcpm_stem = " + e.stem + "\n";
            }
            text += "\n";
            continue;
        }

        // THE DEP CLOSURE — transitive lib deps in link order (the diamond
        // law). This target's compile edge sees every reachable dep's PUBLIC
        // include dir (CMake PUBLIC re-export, two levels down included),
        // not just the direct ones; its link edge below rides the same order.
        const std::vector<std::string> dep_order =
            detail::dep_closure(m.targets, tgt.deps);
        std::string cppflags;
        auto add_dirs = [&](const std::vector<std::string>& dirs) {
            for (const auto& d : dirs) cppflags += (msvc ? " /I" : " -I") + d;
        };
        add_dirs(tgt.include_dirs);
        add_dirs(tgt.public_include_dirs);
        for (const auto& dep_name : dep_order) {
            const auto found = std::find_if(
                m.targets.begin(), m.targets.end(),
                [&](const manifest::target& c) { return c.name == dep_name; });
            if (found != m.targets.end()) add_dirs(found->public_include_dirs);
        }
        // External (vcpkg) dep cflags ride EVERY target's cppflags.
        if (!ext_cppflags.empty()) cppflags += " " + ext_cppflags;
        // The per-target SDK lane rides THIS target's compile edge
        // only — a non-binding target's edge sees no vendor path at all. The
        // global ext_cppflags above stays the vcpkg bake.
        if (!tgt.sdk_cppflags.empty()) cppflags += " " + tgt.sdk_cppflags;
        // Top-level defines ride EVERY app/lib/test compile edge, in
        // declaration order. Custom edges never see them — the custom branch
        // above `continue`s before this block: exclusion is structural, not
        // policed.
        for (const auto& d : m.defines)
            cppflags += (msvc ? " /D" : " -D") + d;
        // Per-target defines (the when-merge channel) ride THIS target's
        // edges, after the global ones — declaration order within each
        // channel; the custom exclusion above applies to both.
        for (const auto& d : tgt.defines)
            cppflags += (msvc ? " /D" : " -D") + d;

        // THE PER-TARGET OPTIMIZE — the target's own level overrides
        // the global channel on THIS target's compile edges; absent (-1) =
        // inherit the global channel (opt_f, already resolved as
        // the mutually-exclusive optimize-or-profile winner). The rules no
        // longer bake opt_f (cxx/cc/cxx_mod dropped it), so the
        // effective level rides cppflags here — the single source of -O for
        // every .c/C++/module edge. The fold lands BEFORE the cppflags_pre_pch
        // snapshot, so the asm channel's -I/-D world sees it too (harmless: the
        // assembler ignores -O). The pch rule KEEPS its baked opt_f — the one
        // documented limitation: per-target opt does not re-tune the .gch
        // (re-tuning would demand per-target .gch paths; PVR_PSP2 has no pch).
        {
            const std::string effective_opt =
                tgt.optimize >= 0 ? detail::opt_flag_for_level(tgt.optimize, tc)
                                  : opt_f;
            if (!effective_opt.empty()) cppflags += " " + effective_opt;
        }

        // The pre-PCH cppflags — the asm channel's -I/-D world. A
        // C++ pch -include into an asm TU is a lie (the C preprocessor
        // cannot parse C++ headers), so the as_cpp edges ride the world
        // WITHOUT it; the pure `as` edges ride no -I/-D at all (no
        // preprocessor — asmFlags alone).
        const std::string cppflags_pre_pch = cppflags;
        // The declared asmFlags, pre-joined (the when-fold has already
        // appended into tgt.asm_flags — one list, both channels).
        std::string asm_flags_str;
        for (const auto& f : tgt.asm_flags) asm_flags_str += " " + f;

        // THE PCH CHANNEL — the staged header + .gch edges, the
        // -include injection, and the freshness wiring. The probed
        // mechanism: -include resolves the header FIRST; the .gch is
        // honored only beside the RESOLVED header — so the .gch is
        // compiled FROM the staged copy (path-consistent), and -include
        // points at the staged path.
        //
        // THE FRESHNESS LAW, honestly: the staged copy + .gch ride
        // ORDER-ONLY — for ORDERING (they must exist before the -include
        // resolves), because ninja's edge inputs ARE $in and a regular dep
        // would hand the .gch to the compiler as a source. But order-only
        // NEVER triggers an mtime rebuild — so freshness rides the
        // ORIGINAL header as a declared input of the target's C++ edges
        // (pch_declared below): edit the header, ninja rebuilds. The
        // compile rule is cxx_pch (compiles $srcs), so the declared header
        // never reaches the command line.
        std::vector<std::string> pch_deps;
        std::string pch_declared; // the original header: the freshness oracle
        if (!tgt.pch.empty()) {
            if (msvc) {
                errs.push_back("target \"" + tgt.name +
                               "\": pch requires the gcc/clang family "
                               "(msvc /Yu is not yet resolvable)");
            } else {
                const std::string pch_dir = build_dir + "/pch/" + tgt.name;
                const std::string staged = pch_dir + "/" + tgt.pch;
                const std::string gch = staged + ".gch";
                text += "build " + staged + ": copy " + tgt.pch + "\n";
                text += "build " + gch + ": pch " + staged + "\n";
                cppflags += " -include " + staged;
                pch_deps.push_back(staged);
                pch_deps.push_back(gch);
                pch_declared = tgt.pch;
            }
        }
        // THE MODULES CHANNEL — the interfaces compile to objects +
        // BMI side effects; the importer edges ride an ORDER-ONLY dep on the
        // interface object (the pch lesson: ninja's edge inputs ARE $in, so a
        // regular dep would hand the BMI path to the compiler as a source —
        // order-only gives ordering AND freshness without $in pollution). The
        // emitter TRANSLATES per the probed family: GCC's gcm.cache lookup is
        // implicit (the .gcm is named by the MODULE NAME, cwd-relative);
        // clang writes the .pcm beside the output .o (named by source stem)
        // and the importer needs an explicit -fmodule-file=<mod>=<path>.
        // Single-level first cut: an interface importing another interface is
        // not yet supported.
        std::vector<std::string> mod_ifaces;
        std::string mod_extra; // clang-only: the -fmodule-file mappings
        if (!tgt.modules.empty()) {
            if (msvc) {
                errs.push_back("target \"" + tgt.name +
                               "\": modules require the gcc/clang family "
                               "(msvc BMI handling is not yet resolvable)");
            } else {
                // -fmodules rides EVERY compile edge of this target (the
                // interfaces AND the importers — both are C++ TUs now).
                cppflags += " -fmodules";
                for (const auto& msrc : p.modules) {
                    const std::string mname = detail::module_name(root, msrc);
                    const std::string mobj =
                        detail::object_path(tgt.name, msrc, build_dir);
                    mod_ifaces.push_back(mobj);
                    // clang: the .pcm lands beside the output .o (probed);
                    // the importer's -fmodule-file mapping points there. The
                    // mapping keys on the MODULE NAME (scanned), the path on
                    // the source stem — the two are not always the same.
                    if (tc.family != "gcc") {
                        std::string bmi = mobj;
                        bmi.replace(bmi.size() - 2, 2, ".pcm"); // .o -> .pcm
                        mod_extra += " -fmodule-file=" + mname + "=" + bmi;
                    }
                }
            }
        }
        // The importer edges ride cppflags + mod_extra (the -fmodule-file
        // mappings are clang-only; gcc's implicit gcm.cache needs no mapping).
        const std::string imp_cppflags = cppflags + mod_extra;
        // THE IMPORTER/INTERFACE EDGES' RULES: a target WITH modules
        // compiles on rule cxx_mod (no depfile — the module depfile's
        // syntax breaks ninja's gcc parser); a target WITH pch (and no
        // modules) compiles on rule cxx_pch (the declared-header freshness
        // oracle); every other target rides rule cxx (the depfile
        // invariant intact). cxx_mod and cxx_pch both compile $srcs — the
        // declared extras (interface objects, the pch header) ride the
        // edges but never reach the command line.
        std::string compile_rule = "cxx";
        if (!tgt.modules.empty() && !msvc)
            compile_rule = "cxx_mod";
        else if (!tgt.pch.empty() && !msvc)
            compile_rule = "cxx_pch";

        // THE DECLARED EXTRAS on the target's C++ edges: the interface
        // objects (the importers' freshness oracle) and the original pch
        // header (the pch target's freshness oracle). They ride the edge —
        // ninja rebuilds the object when either is newer — and never reach
        // the command line: cxx_mod / cxx_pch compile $srcs, and a .o or a
        // header handed to the compiler is a warning at best, a fatal
        // error at worst. Empty for plain targets (their edges are
        // byte-identical to the pre-declared-extras shape).
        std::string declared_extras;
        for (const auto& o : mod_ifaces) declared_extras += " " + o;
        if (!pch_declared.empty()) declared_extras += " " + pch_declared;
        const bool srcs_rule = (compile_rule != "cxx");

        // The order-only pool: oo_base (pch + after) rides the INTERFACE
        // edges AND the importer edges alike. The module interface objects
        // are NOT in this pool: they ride the importer edges as DECLARED
        // deps (the freshness oracle — an order-only dep orders but never
        // triggers an mtime rebuild, so an importer riding it would keep
        // the old BMI forever). Declaring them also keeps them out of any
        // cycle: an interface edge would order-only dep on its OWN output.
        std::vector<std::string> oo_pool = pch_deps;
        for (const auto& o : after_oo) oo_pool.push_back(o);
        std::string oo_base;
        if (!oo_pool.empty()) {
            std::vector<std::string> oo = oo_pool;
            std::sort(oo.begin(), oo.end());
            oo.erase(std::unique(oo.begin(), oo.end()), oo.end());
            oo_base = " || " + detail::join(oo);
        }

        // The interface edges — emitted ONCE per target. A per-file test
        // target expands into N plans sharing one tgt.name, and the interface
        // object is per-target (object_path keys on tgt.name), so the first
        // plan emits the edge and the rest ride it (order-only + link).
        // The edge declares the pch header too (the interface TU rides the
        // -include, so its freshness oracle is the same) and compiles
        // $srcs — rule cxx_mod's command.
        if (!tgt.modules.empty() && !msvc &&
            emitted_mod_targets.insert(tgt.name).second) {
            for (const auto& msrc : p.modules) {
                const std::string mobj =
                    detail::object_path(tgt.name, msrc, build_dir);
                std::string iface_inputs = msrc;
                if (!pch_declared.empty()) iface_inputs += " " + pch_declared;
                text += "build " + mobj + ": cxx_mod " + iface_inputs +
                        oo_base + "\n";
                text += "  srcs =" + msrc + "\n";
                if (!cppflags.empty())
                    text += "  cppflags =" + cppflags + "\n";
            }
        }

        std::string oo_str = oo_base;

        std::vector<std::string> inputs;
        // The interface objects ride the link inputs (the module's compiled
        // code links into the binary — the importers reference its symbols).
        inputs.insert(inputs.end(), mod_ifaces.begin(), mod_ifaces.end());
        if (tgt.unity > 0) {
            // UNITY BATCHING — the target's sources (glob-sorted,
            // determinism is a law) group into consecutive chunks of
            // tgt.unity; each batch becomes ONE generated .cpp of #include
            // lines, compiled as ONE translation unit. The rule's INPUTS
            // stay root-relative (ninja resolves them from its own cwd);
            // the include CONTENT is relative to the generated file's
            // directory via the per-edge `unity_up` variable (quoted
            // includes resolve from the including file's dir — two
            // resolutions, one variable bridges them). The prefix is
            // computed LEXICALLY from the unity dir's own depth:
            // fs::relative is FORBIDDEN here — it SILENTLY returns "" for
            // a base directory that does not exist yet (probed: libstdc++
            // returns empty + no error — the silent-failure class), and
            // the emitter runs BEFORE ninja creates the directory.
            // Freshness rides twice: the unity rule's edge tracks the
            // sources; the .o's depfile tracks them too.
            const std::string unity_dir = build_dir + "/unity/" + tgt.name;
            std::string up;
            {
                std::string d = unity_dir;
                while (!d.empty()) {
                    const size_t slash = d.find('/');
                    up += "../";
                    d = (slash == std::string::npos)
                            ? std::string()
                            : d.substr(slash + 1);
                }
            }
            size_t i = 0;
            int batch = 1;
            while (i < p.sources.size()) {
                const size_t take = std::min(
                    static_cast<size_t>(tgt.unity), p.sources.size() - i);
                std::vector<std::string> chunk(p.sources.begin() + i,
                                               p.sources.begin() + i + take);
                i += take;
                const std::string unity_src =
                    unity_dir + "/batch" + std::to_string(batch) + ".cpp";
                const std::string unity_obj = detail::object_path(
                    tgt.name,
                    "unity/batch" + std::to_string(batch) + ".cpp",
                    build_dir);
                text += "build " + unity_src + ": unity";
                for (const auto& s : chunk) text += " " + s;
                text += "\n";
                text += "  unity_up = " + up + "\n";
                inputs.push_back(unity_obj);
                text += "build " + unity_obj + ": " + compile_rule + " " +
                        unity_src + declared_extras + oo_str + "\n";
                if (srcs_rule) text += "  srcs =" + unity_src + "\n";
                if (!imp_cppflags.empty())
                    text += "  cppflags =" + imp_cppflags + "\n";
                ++batch;
            }
        } else {
            for (const auto& source : p.sources) {
                const std::string obj =
                    detail::object_path(tgt.name, source, build_dir);
                inputs.push_back(obj);
                // THE SOURCE CLASSIFICATION — the extension picks
                // the channel: .c -> rule cc (the C compiler),
                // .s -> rule as (pure GAS: asmFlags
                // alone ride, no preprocessor), .S -> rule as_cpp
                // (preprocessed: the -I/-D world WITHOUT the pch -include +
                // asmFlags), .asm -> the nasm channel. Everything
                // else rides the C++ channel (the depfile law intact).
                const std::string ext = fs::path(source).extension().string();
                // THE C CHANNEL — .c rides rule cc (tc.cc) on the pre-pch
                // base: the -I/-D world WITHOUT the pch -include (a C++
                // artifact) and WITHOUT the module machinery (modules are
                // C++20's). The extension picks the compiler — not a hope.
                // (Unity batches still ride cxx — a later failing test demands
                // .c-inside-unity, if it ever does.)
                //
                // THE lang OVERRIDE — a target's "lang":"cxx" pulls its .c
                // sources OUT of this channel and down into the C++ channel
                // (the default branch below): tc.cxx (g++) compiles .c as C++,
                // yielding mangled linkage + exception unwinding (aseprite's
                // vendored lua). Absent lang (or "c") keeps the extension's
                // vote. The override is per-target, declared, never inferred.
                if (ext == ".c" && tgt.lang != "cxx") {
                    text += "build " + obj + ": cc " + source + oo_str + "\n";
                    if (!cppflags_pre_pch.empty())
                        text += "  cppflags =" + cppflags_pre_pch + "\n";
                    continue;
                }
                if (ext == ".s") {
                    text += "build " + obj + ": as " + source + oo_str + "\n";
                    if (!asm_flags_str.empty())
                        text += "  cppflags =" + asm_flags_str + "\n";
                    continue;
                }
                if (ext == ".S") {
                    text += "build " + obj + ": as_cpp " + source + oo_str +
                            "\n";
                    const std::string af = cppflags_pre_pch + asm_flags_str;
                    if (!af.empty()) text += "  cppflags =" + af + "\n";
                    continue;
                }
                if (ext == ".asm") {
                    // THE NASM CHANNEL — the per-edge format: the
                    // target's "nasmFormat" override WINS; the inferred
                    // triple format (main.cpp's probe) is the fallback.
                    // Neither: an honest death naming both escape hatches
                    // (nasm is x86-only — a non-x86 triple has no inferred
                    // format).
                    const std::string fmt = tgt.nasm_format.empty()
                                                ? nasm_format
                                                : tgt.nasm_format;
                    if (fmt.empty()) {
                        errs.push_back("target \"" + tgt.name +
                                       "\": source \"" + source +
                                       "\": no nasm format — declare"
                                       " \"nasmFormat\" or build for an x86"
                                       " triple");
                        continue;
                    }
                    // THE .INC FRESHNESS LAW — nasm's -MD does NOT track
                    // %include (probed: nasm 2.16.01's depfile names the
                    // MAIN FILE ALONE), so the depfile cannot carry the
                    // include's freshness. The emitter declares the
                    // source's sibling .inc files as REGULAR inputs: an
                    // edit dirties the edge, nasm re-runs, the new value
                    // flows. (Order-only was the first idea — PROVEN WRONG:
                    // ninja's order-only deps enforce ORDER, not FRESHNESS;
                    // a changed ||-input never dirties the edge.) The
                    // regular inputs ride $in, so the rule's command takes
                    // the source from the per-edge $nasm_src instead —
                    // nasm's command line keeps exactly ONE input file.
                    // The over-dep (a sibling .inc this source never
                    // includes) is the honest cost of nasm's gap — a
                    // missed .inc edit is a stale binary, a bug factory.
                    const fs::path sp(source);
                    std::string inc_inputs;
                    if (!sp.parent_path().empty()) {
                        std::vector<std::string> incs;
                        std::error_code inc_ec;
                        for (const auto& e : fs::directory_iterator(
                                 sp.parent_path(), inc_ec))
                            if (e.path().extension() == ".inc")
                                incs.push_back(e.path().generic_string());
                        std::sort(incs.begin(), incs.end()); // determinism
                        for (const auto& i : incs) inc_inputs += " " + i;
                    }
                    text += "build " + obj + ": nasm " + source + inc_inputs +
                            oo_str + "\n";
                    text += "  nasm_src = " + source + "\n";
                    text += "  nasm_format = " + fmt + "\n";
                    // THE INCLUDE-SEARCH LAW (probed): nasm resolves %include
                    // relative to CWD — unlike gcc's quoted includes, which
                    // search the INCLUDING FILE's directory first. The
                    // source's own directory rides -I, mirroring the
                    // quoted-include resolution (nested includes beyond the
                    // first level are not supported).
                    if (!sp.parent_path().empty())
                        text += "  nasm_includes = -I" +
                                sp.parent_path().generic_string() + "\n";
                    continue;
                }
                text += "build " + obj + ": " + compile_rule + " " + source +
                        declared_extras + oo_str + "\n";
                if (srcs_rule) text += "  srcs =" + source + "\n";
                if (!imp_cppflags.empty())
                    text += "  cppflags =" + imp_cppflags + "\n";
            }
        }

        // The target edge. Link order is semantic: objects first, then dep
        // archives in declared order (-lfoo -lbar order is not cosmetic).
        // A static archive has NO link step — a lib target's
        // systemLibs are structurally excluded (the custom/defines precedent:
        // exclusion is structural, not policed).
        if (tgt.type == "lib" && tgt.linkage != "shared") {
            text += "build " + p.output + ": ar " + detail::join(inputs) +
                    after_oo_str + "\n";
        } else if (tgt.type == "lib") {
            // Shared: solink from own objects AND the dep closure. A shared
            // lib may declare deps (the layered-project law): static dep
            // archives ride $in after the own objects, shared deps ride -l +
            // rpath + order-only. External (vcpkg) libs still ride $ldflags:
            // a .so may reference them. Undefined ninja variables expand to
            // empty, so edges without external libs are unaffected.
            //
            // THE DEP CLOSURE — the same topological order as the app/test
            // link edge: dependents before dependencies, each archive once.
            std::string solink_dep_ldflags;
            std::vector<std::string> solink_dep_oo;
            bool solink_rpath = false;
            for (const auto& dep_name : dep_order) {
                const auto found = std::find_if(
                    m.targets.begin(), m.targets.end(),
                    [&](const manifest::target& c) { return c.name == dep_name; });
                if (found == m.targets.end()) continue;
                if (found->linkage == "shared") {
                    if (solink_dep_ldflags.empty())
                        solink_dep_ldflags = "-L" + build_dir + "/bin";
                    solink_dep_ldflags += " -l" + found->name;
                    if (!msvc && !solink_rpath) {
                        // $ORIGIN is the ELF loader's word for "the binary's
                        // own directory"; @loader_path is the Mach-O loader's
                        // — same meaning, each platform's own vocabulary.
                        solink_dep_ldflags +=
                            apple ? " -Wl,-rpath,'@loader_path'"
                                  : " -Wl,-rpath,'$$ORIGIN'";
                        if (ships_shared)
                            solink_dep_ldflags +=
                                apple ? " -Wl,-rpath,'@loader_path/../lib'"
                                      : " -Wl,-rpath,'$$ORIGIN/../lib'";
                        solink_rpath = true;
                    }
                    solink_dep_oo.push_back(
                        build_dir + "/bin/lib" + found->name + ".so");
                } else {
                    inputs.push_back(build_dir + "/bin/lib" + found->name + ".a");
                }
            }
            //
            // THE EXPORT MAP — a shared lib's declared allowlist
            // rides the solink edge as BOTH a link flag and an order-only
            // dep (the .gch law: ordering without $in pollution —
            // ninja treats every $in token as a file the command receives;
            // the map is a flag's argument, not an input). The map FILE
            // itself is written at generation time (main.cpp's content-diff
            // writer — unchanged bytes never touch mtime, the 0ms
            // law); the edge wires the path. A static lib never reaches
            // this branch (the ar edge above has no solink — structural
            // exclusion, not policed).
            std::string export_map;
            if (!tgt.exports.empty())
                export_map = build_dir + "/exports/" + tgt.name +
                             detail::export_map_ext(tc, triple);
            std::vector<std::string> solink_oo = after_oo;
            for (const auto& o : solink_dep_oo) solink_oo.push_back(o);
            if (!export_map.empty()) solink_oo.push_back(export_map);
            const std::string solink_oo_str =
                solink_oo.empty()
                    ? std::string()
                    : " || " + detail::join(solink_oo);
            text += "build " + p.output + ": solink " + detail::join(inputs) +
                    solink_oo_str + "\n";
            // Same layering as the app/test edge — dep shared libs first,
            // then external libs, then the target's own systemLibs
            // (outermost).
            std::string solink_ldflags = solink_dep_ldflags;
            // THE ABI IDENTITY — the versioned lib's declared MEANING
            // (semantics in, flags out), translated into the platform's own
            // vocabulary. Rides FIRST: the lib's own identity precedes
            // everything it links. ELF: -soname. Mach-O: -install_name —
            // and ALWAYS (ld64's default install_name is the -o path as
            // given, a relative path dyld will never resolve): versioned
            // carries the soname identity under @rpath, unversioned the bare
            // family name. msvc has no soname concept — the structural branch
            // skips the flag (no msvc toolchain exists to pin it; the
            // versioned FILE NAME still rides, platform-neutral).
            const std::string soname_name =
                vcpm::manifest::detail::shared_soname(tgt);
            std::string abi_identity;
            if (!msvc && apple) {
                abi_identity = "-Wl,-install_name,@rpath/" +
                               (soname_name.empty() ? "lib" + tgt.name + ".so"
                                                    : soname_name);
            } else if (!msvc && !soname_name.empty()) {
                abi_identity = "-Wl,-soname," + soname_name;
            }
            if (!abi_identity.empty())
                solink_ldflags =
                    abi_identity +
                    (solink_ldflags.empty() ? std::string()
                                            : " " + solink_ldflags);
            if (!ext_libs.empty())
                solink_ldflags = solink_ldflags.empty()
                                    ? ext_libs
                                    : solink_ldflags + " " + ext_libs;
            // Per-target SDK libs ride between the vcpkg world and
            // the target's own systemLibs (systemLibs stays outermost).
            if (!tgt.sdk_libs.empty())
                solink_ldflags = solink_ldflags.empty()
                                    ? tgt.sdk_libs
                                    : solink_ldflags + " " + tgt.sdk_libs;
            for (const auto& lib : tgt.system_libs)
                solink_ldflags += msvc ? (" " + lib + ".lib") : (" -l" + lib);
            // Per-target frameworks (the when-merge channel) ride the
            // SAME outermost layer as systemLibs — Apple's -framework, the
            // posix emission; the msvc death happens at validation, so an
            // msvc solink edge never carries these.
            for (const auto& fw : tgt.frameworks)
                solink_ldflags += " -framework " + fw;
            // The export map's flag rides LAST (the append-order
            // law — the map steers the whole link, whatever precedes it).
            if (!export_map.empty())
                solink_ldflags +=
                    (solink_ldflags.empty() ? std::string() : " ") +
                    detail::export_map_flag(tc, triple, export_map);
            if (!solink_ldflags.empty())
                text += "  ldflags =" + solink_ldflags + "\n";
            // THE SYMLINK CHAIN — the distro law's second half: .so.N ->
            // the real file, .so -> .so.N. RELATIVE targets (the basename
            // rides the per-edge linkrel variable): the whole bin/ tree
            // relocates without breaking. msvc: no ln, no soname — the
            // structural branch skips the chain (the versioned file name
            // still rides).
            if (!tgt.shared_version.empty() && !msvc) {
                const std::string so_n = build_dir + "/bin/" + soname_name;
                const std::string so_dev =
                    build_dir + "/bin/lib" + tgt.name + ".so";
                text += "build " + so_n + ": symlink " + p.output + "\n";
                text += "  linkrel = " +
                        p.output.substr(p.output.find_last_of('/') + 1) +
                        "\n";
                text += "build " + so_dev + ": symlink " + so_n + "\n";
                text += "  linkrel = " + soname_name + "\n";
            }
        } else {
            // App/test link edge. Static deps ride $in as real file arguments
            // (order is semantic). Shared deps MUST NOT ride $in: a NEEDED
            // entry containing '/' bypasses every loader search path, so we
            // link them with -l (bare NEEDED) + -L, order-only the .so edge
            // (|| — ordering without handing the path to the linker), and pin
            // rpath $ORIGIN so the executable finds its .so without PATH
            // hacks. ninja treats every $in token as a file: flags live in the
            // ldflags variable, not in the input list. That is ninja's grammar,
            // learned the honest way.
            std::string ldflags;
            bool rpath_added = false;
            std::vector<std::string> order_only;
            // The closure rides the link edge in TOPOLOGICAL order —
            // dependents before dependencies, each archive exactly once (the
            // diamond lowers once). dep_order was computed above for the
            // compile edge; the same order governs the link.
            for (const auto& dep_name : dep_order) {
                const auto found = std::find_if(
                    m.targets.begin(), m.targets.end(),
                    [&](const manifest::target& c) { return c.name == dep_name; });
                if (found == m.targets.end()) continue; // validation rejected already
                if (found->linkage == "shared") {
                    if (ldflags.empty()) ldflags = "-L" + build_dir + "/bin";
                    ldflags += " -l" + found->name;
                    if (!msvc && !rpath_added) {
                        // The loader's own word for the binary's home —
                        // $ORIGIN on ELF, @loader_path on Mach-O (the solink
                        // branch carries the same law).
                        ldflags += apple ? " -Wl,-rpath,'@loader_path'"
                                         : " -Wl,-rpath,'$$ORIGIN'";
                        if (ships_shared)
                            ldflags +=
                                apple ? " -Wl,-rpath,'@loader_path/../lib'"
                                      : " -Wl,-rpath,'$$ORIGIN/../lib'";
                        rpath_added = true;
                    }
                    order_only.push_back(build_dir + "/bin/lib" + found->name + ".so");
                } else {
                    inputs.push_back(build_dir + "/bin/lib" + found->name + ".a");
                }
            }
            text += "build " + p.output + ": link " + detail::join(inputs);
            // The `after` order-only joins the shared-lib order-only set: one
            // uniform ordering clause, not cherry-picked edges.
            for (const auto& o : after_oo) order_only.push_back(o);
            if (!order_only.empty())
                text += " || " + detail::join(order_only);
            text += "\n";
            // External (vcpkg) libs ride after internal dep archives —
            // order is semantic: objects, internal deps, then the outside world.
            if (!ext_libs.empty())
                ldflags = ldflags.empty() ? ext_libs : ldflags + " " + ext_libs;
            // Per-target SDK libs ride after the vcpkg world, before
            // the target's systemLibs — the outermost law stands.
            if (!tgt.sdk_libs.empty())
                ldflags = ldflags.empty() ? tgt.sdk_libs
                                          : ldflags + " " + tgt.sdk_libs;
            // Per-target systemLibs (the when-merge channel) ride
            // OUTERMOST — after the external world: a system lib is what the
            // outside world itself references, and -l order is semantic.
            // msvc translation: bare .lib names positionally (the msvc branch
            // is structural — no msvc toolchain exists to pin it).
            for (const auto& lib : tgt.system_libs)
                ldflags += msvc ? (" " + lib + ".lib") : (" -l" + lib);
            // Per-target frameworks (the when-merge channel) ride the
            // SAME outermost layer — Apple's -framework, the posix
            // emission; the msvc death happens at validation, so an msvc
            // link edge never carries these.
            for (const auto& fw : tgt.frameworks)
                ldflags += " -framework " + fw;
            if (!ldflags.empty()) text += "  ldflags =" + ldflags + "\n";
        }
        text += "\n";
    }

    // Plugin edges — one provenance-commented section. `after` is
    // universal (law 5): a plugin target's own ordering joins the same
    // order-only machinery as compiled targets. Per-edge `vars` ride as
    // indented assignments (ninja binds them PER-EDGE — confirmed empirically).
    for (const auto& plan : plugin_plans) {
        const manifest::target* tgt = nullptr;
        for (const auto& t : m.targets)
            if (t.name == plan.target_name) {
                tgt = &t;
                break;
            }
        if (!tgt) continue; // unreachable: parse-time binding guarantees it
        std::vector<std::string> after_oo;
        for (const auto& after_name : tgt->after) {
            const auto it = target_outputs.find(after_name);
            if (it != target_outputs.end())
                for (const auto& o : it->second) after_oo.push_back(o);
        }
        std::sort(after_oo.begin(), after_oo.end());
        after_oo.erase(std::unique(after_oo.begin(), after_oo.end()),
                       after_oo.end());
        text += "# plugin target \"" + plan.target_name + "\" (plugin \"" +
                plan.plugin_name + "\")\n";
        for (const auto& e : plan.edges) {
            text += "build " + detail::join(e.outputs) + ": " + e.rule;
            if (!e.inputs.empty()) text += " " + detail::join(e.inputs);
            if (!after_oo.empty()) text += " || " + detail::join(after_oo);
            text += "\n";
            for (const auto& kv : e.vars) // std::map: sorted keys, deterministic
                text += "  " + kv.first + " = " + kv.second + "\n";
        }
        text += "\n";
    }

    // --- the default edge ------------------------------------------------------
    // Every declared output (compiled + custom) rides the default phony. Custom
    // outputs are concrete (instantiated at plan time), so they join the same
    // deterministic sort. target_outputs is keyed by name (std::map → sorted).
    std::vector<std::string> all;
    for (const auto& kv : target_outputs)
        for (const auto& o : kv.second) all.push_back(o);
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    text += "build all: phony " + detail::join(all) + "\n";

    // The CLI-facing test binary list, deterministic and duplicate-free.
    std::sort(r.test_outputs.begin(), r.test_outputs.end());
    r.test_outputs.erase(std::unique(r.test_outputs.begin(), r.test_outputs.end()),
                         r.test_outputs.end());

    // THE EDGE LOOP'S OWN DEATHS join the verdict — the msvc/pch/asm
    // honest deaths pushed DURING emission (after the plan-time check at the
    // top) still kill generation. The swallowed-deaths gap, closed: an
    // error is an error wherever it is born.
    if (!errs.empty()) {
        r.errors = std::move(errs);
        return r; // r.ok stays false (the default) — the graph never ships.
    }

    r.ok = true;
    return r;
}

} // namespace vcpm::ninja