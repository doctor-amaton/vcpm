// src/vcpm/build.cpp — the build pipeline organ: the shared generation path,
// the compile-DB birth, the configure probes, the export maps, the lint pass.
#include "vcpm/build.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "vcpm/cli_state.hpp"
#include "vcpm/cli_util.hpp"
#include "vcpm/compdb.hpp"
#include "vcpm/glob.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/ninja.hpp"
#include "vcpm/resolution.hpp"
#include "vcpm/toolchains.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {
namespace {

// THE NASM FORMAT INFERENCE — the triple's OWN words (the
// platform-identity law): x86_64/amd64 -> win64 (windows), macho64 (apple),
// elf64 (everything else — linux/posix); i386..i686 -> win32 (windows),
// elf32 (everything else). Non-x86: "" — nasm is x86-only; the honest gap
// (a per-target "nasmFormat" override can still rescue a flat binary).
std::string infer_nasm_format(const std::string& triple) {
    const bool win = triple.find("mingw") != std::string::npos ||
                     triple.find("windows") != std::string::npos;
    const bool apple = triple.find("darwin") != std::string::npos ||
                       triple.find("apple") != std::string::npos;
    if (triple.rfind("x86_64", 0) == 0 || triple.rfind("amd64", 0) == 0)
        return win ? "win64" : (apple ? "macho64" : "elf64");
    if (triple.rfind("i386", 0) == 0 || triple.rfind("i486", 0) == 0 ||
        triple.rfind("i586", 0) == 0 || triple.rfind("i686", 0) == 0)
        return win ? "win32" : "elf32";
    return "";
}

// THE PACKAGER ENVIRONMENT LAW. The distro's words are honored ONLY
// when opted in: CC/CXX/AR override the tool names; CXXFLAGS/LDFLAGS are
// APPENDED AFTER the semantic flags — the order law: distro
// hardening overrides win cleanly, never fight them. Whitespace-split, no
// shell quoting games: packagers pass flag lists, not command lines.
// CC rides the C channel (the .c edges), exactly as CXX rides cxx.
static void apply_distro_env(vcpm::ninja::toolchain& tc) {
    if (!g_respect_env) return;
    if (const char* cc = std::getenv("CC"); cc != nullptr && *cc != '\0')
        tc.cc = cc;
    if (const char* cxx = std::getenv("CXX"); cxx != nullptr && *cxx != '\0')
        tc.cxx = cxx;
    if (const char* ar = std::getenv("AR"); ar != nullptr && *ar != '\0')
        tc.ar = ar;
    const auto append_env = [](const char* name,
                               std::vector<std::string>& into) {
        const char* v = std::getenv(name);
        if (v == nullptr) return;
        const std::string s(v);
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() &&
                   std::isspace(static_cast<unsigned char>(s[i])))
                ++i;
            const size_t b = i;
            while (i < s.size() &&
                   !std::isspace(static_cast<unsigned char>(s[i])))
                ++i;
            if (i > b) into.push_back(s.substr(b, i - b));
        }
    };
    append_env("CXXFLAGS", tc.cflags);
    append_env("LDFLAGS", tc.ldflags);
}

} // namespace

// --- the build pipeline (shared by build/test/run) ----------------------------

int run_ninja(const std::string& root) {
    if (!have_command("ninja")) {
        std::fputs("vcpm: error: ninja not found on PATH\n", stderr);
        return 1;
    }
    const std::string cmd =
        "ninja -C '" + root + "' -f '" + g_build_prefix + "/build.ninja'";
    int status = std::system(cmd.c_str());
    if (status == -1) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

namespace {

// Births .build/compile_commands.json from the graph : queries ninja's
// own compdb over the freshly written build file, normalizes, writes. The DB
// is born BEFORE ninja runs — even a build that fails to compile births it
// (it is a graph query, not a compile product). Best-effort by contract:
// failure warns honestly, never fails the build over a derived artifact.
// The query asks for BOTH compile rules — cxx (C++) and cc (the C
// channel); an LSP that sees only one channel sees half the project.
bool birth_compile_db(const std::string& root_s, size_t& entries) {
    const std::string cmd =
        "ninja -C '" + root_s + "' -f '" + g_build_prefix +
        "/build.ninja' -t compdb cxx cc";
    const auto rr = vcpm::compdb::render(capture_stdout(cmd));
    if (!rr.ok) {
        std::fprintf(stderr, "vcpm: warning: compile DB not born (%s)\n",
                     rr.error.c_str());
        return false;
    }
    const fs::path db =
        fs::path(root_s) / g_build_prefix / "compile_commands.json";
    std::ofstream out(db, std::ios::binary | std::ios::trunc);
    out << rr.text;
    out.close();
    if (!out) {
        std::fprintf(stderr, "vcpm: warning: cannot write %s\n",
                     db.string().c_str());
        return false;
    }
    entries = rr.entries;
    return true;
}

// --- Configure probes — the measurement, not the gate -------------------
//
// A top-level "probes" block declares compile-time feature measurements. Each
// check runs against the ACTIVE toolchain (the axis profile when live —
// never blindly the host): the cxx that compiles the project's targets. The
// measurement TU is deliberately minimal — active cxx + the project's std
// translation (the SAME translator the emitter uses: semantics in, flags out).
// No project defines, no arch flags: a probe measures the toolchain's default
// environment plus the std the manifest declares. A check that needs more is
// a future test's job.
//
// The hasSymbol oracle is a CALL, not an address-of: `extern "C" int <sym>(...)`
// followed by `<sym>()` — an address comparison folds away under -O3 (the
// lying-oracle lesson, one octave up); a call to an external function
// cannot be elided, and the linker resolves by NAME, so the verdict is honest
// for function and data symbols alike.
//
// Two routes, because a preincluded header may ALREADY declare the symbol
// (glibc's sys/mman.h declares memfd_create; the self-declared extern "C"
// twin then conflicts with it, and the compile dies on the COLLISION, not
// on the symbol's absence — a false "no" for a symbol that links):
//   - the declaration route: the probe's own extern "C" declaration + call
//     (sound when nothing else declares the symbol);
//   - the header route: the header's own declaration + the address stored
//     to a VOLATILE pointer. The store is a side effect the optimizer
//     cannot elide, so the relocation survives every -O level and the
//     linker resolves by name — the same honesty as the call, measured
//     through the declaration the project actually sees.
// Either route passing means the symbol links.
//
// The verdicts land in <build_dir>/generated/<header> as deterministic
// "#define <NAME> 1" / "/* #undef <NAME> */" lines, written ONLY when the
// bytes differ: an unchanged tree never touches the mtime, so ninja rebuilds
// nothing (the 0ms-rebuild law, earned without a cache file). The generated
// dir rides every BUILT-IN app/lib/test target's include path (the defines
// precedent: custom and plugin edges never see it — structural exclusion).

// One measurement TU, one compile/link measurement. The verdict: true = the
// probe PASSED (the macro defines), false = it failed (undef). A failed
// measurement is a VERDICT, never a build death.
static bool run_probe_check(const std::string& cxx_cmd,
                            const vcpm::manifest::probe_check& pc,
                            const fs::path& tu_path, bool via_header) {
    std::string tu;
    for (const auto& h : pc.headers) tu += "#include <" + h + ">\n";
    if (!pc.has_header.empty()) {
        tu += "#include <" + pc.has_header + ">\n";
    } else if (!pc.has_symbol.empty()) {
        if (via_header) {
            // The header route: the preincluded declaration stands; the
            // volatile store keeps the address measurement alive at -O3.
            tu += "int main() { volatile auto p = &" + pc.has_symbol +
                  "; (void)p; return 0; }\n";
        } else {
            // The declaration route: declared extern "C" (the probe's
            // documented semantics — the wire names a symbol, the
            // measurement reaches it as a C symbol) and CALLED: the call
            // survives every optimization level.
            tu += "extern \"C\" int " + pc.has_symbol + "(...);\n";
            tu += "int main() { return " + pc.has_symbol + "(); }\n";
        }
    } else {
        tu += pc.compiles + "\n";
    }
    {
        std::ofstream out(tu_path, std::ios::binary);
        out << tu;
    }
    // hasHeader/compiles: -fsyntax-only — compilation IS the measurement.
    // hasSymbol: full compile+link to a throwaway binary — the LINK is the
    // measurement (default link flags: libc + the toolchain's own defaults).
    std::string cmd = cxx_cmd;
    const bool link_step = !pc.has_symbol.empty();
    if (link_step)
        cmd += " -o '" + (tu_path.parent_path() / "vcpm-probe-bin").string() + "'";
    else
        cmd += " -fsyntax-only";
    cmd += " '" + tu_path.string() + "'";
    std::string out_txt;
    const int rc = capture_cmd(cmd, out_txt);
    std::error_code ec;
    fs::remove(tu_path, ec);
    if (link_step) fs::remove(tu_path.parent_path() / "vcpm-probe-bin", ec);
    return rc == 0;
}

// Runs the whole probe block: measures every check against the ACTIVE
// toolchain, records the verdicts in the generated header, and wires
// <build_dir>/generated into every built-in app/lib/test target. Returns
// false ONLY on an infrastructure death (unwritable header) — a failed
// measurement is a verdict, never a death.
static bool run_configure_probes(vcpm::manifest::model& m,
                                 const vcpm::ninja::toolchain& tc,
                                 const std::string& root_s) {
    const std::string gen_rel = g_build_prefix + "/generated";
    // 1. MEASURE — declaration order, one TU per check, active toolchain.
    const std::string cxx_cmd =
        "'" + tc.cxx + "' " + vcpm::ninja::detail::std_flag(m, tc);
    const fs::path tmp_base = fs::temp_directory_path();
    std::vector<std::string> verdicts;
    for (size_t i = 0; i < m.probes.checks.size(); ++i) {
        const auto& pc = m.probes.checks[i];
        const fs::path tu =
            tmp_base / ("vcpm-probe-" + std::to_string(::getpid()) + "-" +
                        std::to_string(i) + ".cpp");
        bool passed = run_probe_check(cxx_cmd, pc, tu, false);
        if (!passed && !pc.has_symbol.empty() && !pc.headers.empty()) {
            // The declaration route died — possibly on a collision with a
            // header that already declares the symbol. Measure through the
            // header's own declaration before recording a "no".
            passed = run_probe_check(cxx_cmd, pc, tu, true);
        }
        if (passed)
            verdicts.push_back("#define " + pc.define + " 1");
        else
            verdicts.push_back("/* #undef " + pc.define + " */");
    }
    // 2. RECORD — deterministic header: guard derived from the name, verdicts
    //    in declaration order, NO timestamp (byte-stability is the law: an
    //    unchanged tree must not touch the mtime).
    std::string base = m.probes.header;
    const auto slash = base.find_last_of('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    std::string guard;
    for (char c : base)
        guard +=
            (std::isalnum(static_cast<unsigned char>(c))
                 ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                 : '_');
    std::string body;
    body += "// Generated by vcpm — configure probe verdicts. Do not edit:\n";
    body += "// every line is MEASURED against the active toolchain, not assumed.\n";
    body += "#ifndef " + guard + "\n#define " + guard + "\n";
    for (const auto& v : verdicts) body += v + "\n";
    body += "#endif // " + guard + "\n";
    // 3. WRITE IFF DIFFERENT — the 0ms-rebuild law.
    const fs::path hdr = fs::path(root_s) / gen_rel / m.probes.header;
    std::string existing;
    {
        std::ifstream in(hdr, std::ios::binary);
        existing.assign((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
    }
    if (existing != body) {
        std::error_code ec;
        fs::create_directories(hdr.parent_path(), ec);
        std::ofstream out(hdr, std::ios::binary);
        if (!out) {
            std::fprintf(stderr,
                         "vcpm: error: cannot write generated header: %s\n",
                         hdr.string().c_str());
            return false;
        }
        out << body;
    }
    // 4. WIRE — the generated dir rides every BUILT-IN app/lib/test target's
    //    include path. Custom and plugin edges never see it: structural
    //    exclusion (the defines precedent), not policed. The compile DB is
    //    derived from the ninja graph, so it inherits the wiring for free.
    for (auto& t : m.targets) {
        if (vcpm::manifest::detail::is_target_type(t.type) && t.type != "custom")
            t.include_dirs.push_back(gen_rel);
    }
    return true;
}

// Runs the probe blocks LOWERED from path deps — the SAME measurement as
// run_configure_probes, per package. Each dep's verdicts land in
// <build_dir>/generated/<pkg>/<header>, and the generated dir rides EVERY
// built-in target's include path (the root-probe WIRE precedent, per package
// — custom and plugin edges never see it: structural exclusion). The
// measurement uses the ACTIVE toolchain + the ROOT's std translation: the
// lowered dep targets compile under the root's std channel (there is no
// per-target std), so the probe measures the environment the sources
// actually see. Returns false ONLY on an infrastructure death (unwritable
// header) — a failed measurement is a verdict, never a death.
static bool run_dep_probes(vcpm::manifest::model& m,
                           const vcpm::ninja::toolchain& tc,
                           const std::string& root_s) {
    if (m.dep_probes.empty()) return true;
    const std::string gen_rel = g_build_prefix + "/generated";
    const std::string cxx_cmd =
        "'" + tc.cxx + "' " + vcpm::ninja::detail::std_flag(m, tc);
    const fs::path tmp_base = fs::temp_directory_path();
    for (const auto& dp : m.dep_probes) {
        // 1. MEASURE — declaration order, one TU per check, active toolchain.
        std::vector<std::string> verdicts;
        for (size_t i = 0; i < dp.block.checks.size(); ++i) {
            const auto& pc = dp.block.checks[i];
            const fs::path tu =
                tmp_base / ("vcpm-depprobe-" + std::to_string(::getpid()) +
                            "-" + dp.pkg + "-" + std::to_string(i) + ".cpp");
            bool passed = run_probe_check(cxx_cmd, pc, tu, false);
            if (!passed && !pc.has_symbol.empty() && !pc.headers.empty()) {
                // The declaration route died — possibly on a collision with a
                // header that already declares the symbol. Measure through the
                // header's own declaration before recording a "no".
                passed = run_probe_check(cxx_cmd, pc, tu, true);
            }
            if (passed)
                verdicts.push_back("#define " + pc.define + " 1");
            else
                verdicts.push_back("/* #undef " + pc.define + " */");
        }
        // 2. RECORD — deterministic header: guard derived from the name,
        //    verdicts in declaration order, NO timestamp (byte-stability is
        //    the law: an unchanged tree must not touch the mtime).
        std::string base = dp.block.header;
        const auto slash = base.find_last_of('/');
        if (slash != std::string::npos) base = base.substr(slash + 1);
        std::string guard;
        for (char c : base)
            guard +=
                (std::isalnum(static_cast<unsigned char>(c))
                     ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                     : '_');
        std::string body;
        body += "// Generated by vcpm — configure probe verdicts (dep \"" +
                dp.pkg + "\"). Do not edit:\n";
        body += "// every line is MEASURED against the active toolchain, not assumed.\n";
        body += "#ifndef " + guard + "\n#define " + guard + "\n";
        for (const auto& v : verdicts) body += v + "\n";
        body += "#endif // " + guard + "\n";
        // 3. WRITE IFF DIFFERENT — the 0ms-rebuild law.
        const fs::path hdr =
            fs::path(root_s) / gen_rel / dp.pkg / dp.block.header;
        std::string existing;
        {
            std::ifstream in(hdr, std::ios::binary);
            existing.assign((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
        }
        if (existing != body) {
            std::error_code ec;
            fs::create_directories(hdr.parent_path(), ec);
            std::ofstream out(hdr, std::ios::binary);
            if (!out) {
                std::fprintf(stderr,
                             "vcpm: error: cannot write generated header: %s\n",
                             hdr.string().c_str());
                return false;
            }
            out << body;
        }
        // 4. WIRE — the dep's generated dir rides every BUILT-IN target's
        //    include path (the root-probe precedent, per package). Custom and
        //    plugin edges never see it: structural exclusion. The compile DB
        //    is derived from the ninja graph, so it inherits the wiring free.
        const std::string dep_gen_rel = gen_rel + "/" + dp.pkg;
        for (auto& t : m.targets) {
            if (vcpm::manifest::detail::is_target_type(t.type) &&
                t.type != "custom")
                t.include_dirs.push_back(dep_gen_rel);
        }
    }
    return true;
}

// --- The export maps ------------------------------------------------
//
// For every shared-lib target that declares "exports", write the
// platform-native export map under <build_dir>/exports/<target>.<ext>.
// The bytes derive from the SAME allowlist the emitter wires onto the
// solink edge (ninja.hpp's detail::export_map_ext / export_map_flag —
// one table, two callers): a GNU version script on ELF/GCC/Clang, a
// Mach-O exported-symbols list on Apple, a module-definition file on
// MSVC. The emitter owns the FLAG; this function owns the BYTES.
//
// WRITE IFF DIFFERENT — the 0ms-rebuild law : unchanged bytes
// never touch the mtime, so the order-only solink edge never fires a
// pointless relink. Static libs are structurally inert (no file, no
// flag — the systemLibs precedent): the allowlist is accepted at parse,
// but no solink edge exists to consume it.

static bool write_export_maps(const vcpm::manifest::model& m,
                              const vcpm::ninja::toolchain& tc,
                              const std::string& root_s,
                              const std::string& triple) {
    for (const auto& tgt : m.targets) {
        if (tgt.type != "lib" || tgt.linkage != "shared" ||
            tgt.exports.empty())
            continue;
        // sorted + deduped — the determinism law (two runs, same bytes)
        std::vector<std::string> syms(tgt.exports);
        std::sort(syms.begin(), syms.end());
        syms.erase(std::unique(syms.begin(), syms.end()), syms.end());
        const std::string ext =
            vcpm::ninja::detail::export_map_ext(tc, triple);
        std::string body;
        if (ext == ".def") {
            // MSVC module definition: EXPORTS, one symbol per line
            body = "EXPORTS\n";
            for (const auto& s : syms) body += "  " + s + "\n";
        } else if (ext == ".exp") {
            // Apple exported-symbols list: one symbol per line, with the
            // Mach-O leading-underscore convention
            for (const auto& s : syms) body += "_" + s + "\n";
        } else {
            // GNU version script: the global: allowlist; local: *;
            // demotes everything else to local visibility — the leak
            // class (internal helpers, --whole-archive stubs) dies here
            body = "{\n  global:\n";
            for (const auto& s : syms) body += "    " + s + ";\n";
            body += "  local:\n    *;\n};\n";
        }
        const fs::path path =
            fs::path(root_s) / g_build_prefix / "exports" / (tgt.name + ext);
        std::string existing;
        {
            std::ifstream in(path, std::ios::binary);
            existing.assign((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
        }
        if (existing != body) {
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            std::ofstream out(path, std::ios::binary);
            if (!out) {
                std::fprintf(stderr,
                             "vcpm: error: cannot write export map: %s\n",
                             path.string().c_str());
                return false;
            }
            out << body;
        }
    }
    return true;
}
} // namespace

project_generation generate_project(const std::string& manifest) {
    project_generation g;
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return g;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto vr = vcpm::manifest::validate(ss.str(), manifest);
    if (!vr.ok) {
        print_diagnostics(manifest, vr.errors);
        return g;
    }
    g.manifest = vr.manifest;

    // The profile RELOCATES the tree — .build/<profile> native,
    // .build/<triple>/<profile> under the axis. ABSENT profile = today's
    // .build unchanged (every existing path oracle untouched). Every
    // consumer of g_build_prefix (the emitter, run_ninja, the DB birth,
    // compdb --link, the run binary) reads the global AFTER this point —
    // generate_project is the single gate every verb passes through.
    if (!g.manifest.profile.empty()) {
        g_build_prefix = g_target_axis
                             ? ".build/" + g_target.triple + "/" +
                                   g.manifest.profile
                             : ".build/" + g.manifest.profile;
    }

    const fs::path root = fs::path(manifest).parent_path();
    g.root_s = root.empty() ? std::string(".") : root.string();

    // The lock is read through the SAME channel install reads it (a
    // corrupt vcpm.lock fails the build at parse time — fail fast), and the
    // git channel resolves BEFORE the merge rewrites git-kind entries to
    // path-kind. The dead-rev test pins this: `vcpm build` dies naming the
    // pin, exactly like install.
    vcpm::lockfile::model lock_model;
    if (!read_lockfile(g.root_s, lock_model)) return g;
    std::map<std::string, vcpm::lockfile::git_pin> git_pins;
    // Registry deps forward FIRST (the install path's law).
    if (!resolve_registry_deps(g.manifest, manifest)) return g;
    if (!resolve_git_deps(g.manifest, manifest, g.root_s, lock_model,
                          git_pins))
        return g;

    // Path deps are consumed in place — the merge happens at the
    // MODEL level, before anything consumes m.deps or m.targets: dep lib
    // targets lower into the graph, ambient lib names inject into every
    // app/test target's deps, and the dep's vcpkg-channel deps join the
    // root's map (first-wins). After the merge, m.deps holds only
    // vcpkg-channel truth — the guard below sees exactly that. The
    // CMake bridge writes its resolved flags straight into g.ext_deps —
    // the same map the vcpkg channel fills, the same emitter law consumes.
    if (!merge_path_deps(g.manifest, manifest, &g.ext_deps, &lock_model,
                         &git_pins, current_platform_identity(), nullptr))
        return g;

    bool found = false;
    vcpm::ninja::toolchain tc = probe_toolchain(found);
    if (!found) {
        std::fputs("vcpm: error: no C++ compiler found (tried g++, clang++)\n",
                   stderr);
        return g;
    }

    // THE HOST/TARGET SPLIT — with the axis live, the emitter's
    // toolchain IS the profile's: the declared cxx/cc run every app/lib/test
    // edge, the declared ar archives, and the profile's cflags/ldflags ride
    // those command lines (appended last — the documented order law). A
    // profile naming only cc borrows it as cxx (the schema demands >=1
    // compiler); an unnamed ar falls back to the host's (GNU ar is
    // architecture-blind — a documented fallback, not a hope).
    if (g_target_axis) {
        vcpm::ninja::toolchain cross;
        cross.family = vcpm::toolchains::infer_family(g_target.cc,
                                                      g_target.cxx);
        cross.cxx = g_target.cxx.empty() ? g_target.cc : g_target.cxx;
        // The C channel — .c rides the profile's cc; a profile naming
        // only cxx borrows it (the documented fallback), a cc-only profile
        // already made cxx = cc (the schema demands >=1 compiler).
        cross.cc = g_target.cc.empty() ? cross.cxx : g_target.cc;
        cross.ar = g_target.ar.empty() ? tc.ar : g_target.ar;
        cross.cflags = g_target.cflags;
        cross.ldflags = g_target.ldflags;
        tc = cross;
    }

    // THE SANITIZER RIDE — --sanitize rides compile AND link edges
    // (ASan/UBSan/TSan need the flag at BOTH stages: the runtime ships with
    // the link). SEMANTICS IN, FLAGS OUT: the CLI's words (asan|ubsan|tsan,
    // validated at strip time) translate to the PROBED toolchain's OWN
    // vocabulary — GCC knows address/undefined/thread, clang knows both
    // spellings. One flag, both edges.
    if (!g_sanitize.empty()) {
        std::string translated;
        size_t pos = 0;
        while (pos <= g_sanitize.size()) {
            const size_t comma = g_sanitize.find(',', pos);
            const std::string member =
                g_sanitize.substr(pos, comma == std::string::npos
                                          ? std::string::npos
                                          : comma - pos);
            if (!translated.empty()) translated += ",";
            if (tc.family == "gcc") {
                if (member == "asan") translated += "address";
                else if (member == "ubsan") translated += "undefined";
                else if (member == "tsan") translated += "thread";
                else translated += member; // strip-validated: unreachable
            } else {
                translated += member;
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        const std::string flag = "-fsanitize=" + translated;
        tc.cflags.push_back(flag);
        tc.ldflags.push_back(flag);
    }

    // --lto and --coverage ride compile AND link edges (the
    // --sanitize template): -flto needs the flag at BOTH stages (the IR
    // compiles in, the LTO link resolves it); --coverage likewise (.gcno at
    // compile, the gcov runtime records at run). gcc/clang vocabulary — the
    // msvc branches (/LTCG; coverage has no msvc shape) are a known gap.
    if (g_lto) {
        tc.cflags.push_back("-flto");
        tc.ldflags.push_back("-flto");
    }
    if (g_coverage) {
        tc.cflags.push_back("--coverage");
        tc.ldflags.push_back("--coverage");
    }

    // The packager environment rides LAST — after the axis fold: an
    // opted-in distro's words override even the declared cross profile. No
    // opt-in, no effect (apply_distro_env returns instantly; the switch is
    // the flag's, not the environment's).
    apply_distro_env(tc);

    // The platform axis — probe the target platform, then fold every
    // matching "when" block into its target at the MODEL level. One pass,
    // every target — including the path-dep libs merged in above (one law,
    // every target). Native (no --target): the host's own words.
    // With the target axis live: the resolved profile IS the identity.
    // This merge PRECEDES the deps guard below — a matching block's
    // deps join m.deps here, and the guard resolves them through pkg-config
    // like any other vcpkg-channel dep. Resolution dies before artifacts.
    merge_when_blocks(g.manifest,
                      g_target_axis ? target_platform_identity(tc)
                                    : probe_platform(tc));

    // The vendor SDK channel resolves HERE — after the when-block
    // fold (a matching block's "sdk" deps join the map above, and this
    // resolves exactly what the build will bind) and BEFORE the vcpkg deps
    // guard (an SDK-only project's map is now empty: channel independence
    // — no pkg-config demand, no .dependencies/ requirement). The
    // consumption law erased the sdk-kind entries; the resolved flags ride
    // the same ext_deps map the vcpkg channel fills.
    // The gate opens for the prebuilt kind too — a prebuilt-only
    // project MUST reach the vendor lane (the deps guard would otherwise
    // treat a prebuilt dep as a vcpkg-channel port and die at pkg-config:
    // a ninja mystery the lane exists to prevent).
    const bool has_prebuilt_deps = std::any_of(
        g.manifest.deps.begin(), g.manifest.deps.end(),
        [](const auto& kv) { return kv.second.source_kind == "prebuilt"; });
    if ((!g.manifest.sdks.empty() || has_prebuilt_deps) &&
        !resolve_sdk_deps(g.manifest, g.ext_deps, g.root_s))
        return g;

    // The deps guard : top-level deps are the vcpkg channel. Pre-install
    // -> honest pointer, not a mystery. Post-install -> every dep resolved
    // through pkg-config; the flags ride into the emitter verbatim. The
    // map holds the when-block merge too — same channel, same law.
    if (!g.manifest.deps.empty() &&
        !resolve_external_deps(manifest, g.root_s, g.manifest.deps,
                               g.ext_deps))
        return g;

    // Configure probes — measure against the ACTIVE toolchain, record
    // the verdicts, wire the generated dir into the built-in targets. A
    // failed measurement is a verdict; only an infrastructure death
    // (unwritable header) stops the build here.
    if (g.manifest.has_probes &&
        !run_configure_probes(g.manifest, tc, g.root_s))
        return g;

    // Dep-lowered probes — the SAME measurement, per package. A path dep's
    // "probes" block rides the merge as a recorded demand (resolution.cpp's
    // merge_one record site); measured HERE, at generate time, against the
    // active toolchain, and its generated dir wired into every built-in
    // target. A dep whose headers #include their generated config (the laf
    // base/config.h shape) only compiles once this runs.
    if (!g.manifest.dep_probes.empty() &&
        !run_dep_probes(g.manifest, tc, g.root_s))
        return g;

    // Plugin orchestration — the shared resolve_plugins() (see above):
    // resolve bound plugins, invoke one-per-plugin-type-target (target-name
    // sorted — determinism is a law), validate every response. The required
    // tools probe is a BUILD-PATH gate only: probed
    // BEFORE ninja runs, so a missing tool is an honest diagnostic, not a
    // mid-build failure.
    auto pr = resolve_plugins(g.manifest, g.root_s, g.ext_deps);
    for (const auto& plan : pr.plans) {
        for (const auto& tool : plan.required_tools) {
            if (vcpm::plugins::find_on_path(tool).empty()) {
                pr.errors.push_back("plugin \"" + plan.plugin_name +
                                    "\" (target \"" + plan.target_name +
                                    "\") requires tool \"" + tool +
                                    "\", which is not on PATH");
            }
        }
    }
    report_plugin_errors(manifest, pr.errors);
    if (!pr.errors.empty()) return g;

    // THE NASM CHANNEL'S PROBE GATE + FORMAT INFERENCE. Any .asm
    // source demands nasm on PATH (the probe law — have_command decides;
    // absent dies honestly naming the tool). The object format infers from
    // the ACTIVE triple (the axis profile when live, the host's
    // -dumpmachine otherwise); the per-target "nasmFormat" override wins in
    // the emitter (the inferred format is the fallback — an empty inference
    // with no override dies there, naming both escape hatches).
    std::string nasm_format;
    bool has_asm_src = false;
    for (const auto& tgt : g.manifest.targets) {
        for (const auto& pattern : tgt.src) {
            for (const auto& f :
                 vcpm::glob::glob_expand(fs::path(g.root_s), pattern)) {
                if (fs::path(f).extension() == ".asm") {
                    has_asm_src = true;
                    break;
                }
            }
            if (has_asm_src) break;
        }
        if (has_asm_src) break;
    }
    if (has_asm_src) {
        if (!have_command("nasm")) {
            std::fputs("vcpm: error: the .asm channel requires nasm on PATH"
                       " (install it, or use .s/.S sources)\n",
                       stderr);
            return g;
        }
        const std::string triple =
            g_target_axis ? g_target.triple
                          : current_platform_identity().triple;
        nasm_format = infer_nasm_format(triple);
    }

    // THE EXPORT MAPS — written BEFORE emit: the solink edge
    // references their paths, and the content-diff write preserves the
    // mtime across no-op rebuilds (the 0ms law). The ACTIVE triple picks
    // the map's shape (msvc .def / apple .exp / everything else .ver —
    // the same discriminator the emitter's flag translation reads).
    const std::string active_triple =
        g_target_axis ? g_target.triple : current_platform_identity().triple;
    if (!write_export_maps(g.manifest, tc, g.root_s, active_triple))
        return g;

    // ${triplet} — resolve the include-path variable against the installed
    // triplet BEFORE the emitter sees the model: the emitter takes plain
    // paths, the variable is a resolution concern, not an emission one.
    if (!expand_triplet_vars(g.manifest, g.root_s)) return g;

    const auto emitted =
        vcpm::ninja::emit(g.manifest, tc, fs::path(g.root_s), g.ext_deps,
                          manifest, pr.plans, g_build_prefix, nasm_format,
                          active_triple);
    if (!emitted.ok) {
        for (const auto& e : emitted.errors)
            std::fprintf(stderr, "%s: error: %s\n", manifest.c_str(), e.c_str());
        return g;
    }

    fs::create_directories(fs::path(g.root_s) / g_build_prefix);
    {
        std::ofstream out(fs::path(g.root_s) / g_build_prefix / "build.ninja",
                          std::ios::binary | std::ios::trunc);
        out << emitted.text;
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         (fs::path(g.root_s) / g_build_prefix / "build.ninja")
                             .c_str());
            return g;
        }
    }

    g.db_ok = birth_compile_db(g.root_s, g.db_entries);
    g.test_outputs = emitted.test_outputs;
    g.ok = true;
    return g;
}

// THE LINT PASS — --lint runs clang-tidy on the compiled sources.
// Probe-gated (the probe law: have_command decides — absent clang-tidy dies
// honestly naming the tool). The default check set catches real bugs
// (clang-analyzer + bugprone; style silenced by the leading -*). Warnings
// are REPORTED, not fatal — clang-tidy's own exit law (warnings exit 0
// unless --warnings-as-errors). The output rides stdout (the log).
int run_lint_pass(const project_generation& g) {
    if (!have_command("clang-tidy")) {
        std::fputs("vcpm: error: --lint requires clang-tidy on PATH "
                   "(install it, or drop --lint)\n",
                   stderr);
        return 1;
    }
    const std::string std_arg = g.manifest.std_value.empty()
                                    ? std::string()
                                    : " -std=" + g.manifest.std_value;
    for (const auto& tgt : g.manifest.targets) {
        if (tgt.type == "custom" || tgt.src.empty()) continue;
        std::vector<std::string> sources;
        for (const auto& pattern : tgt.src) {
            auto found = vcpm::glob::glob_expand(fs::path(g.root_s), pattern);
            sources.insert(sources.end(), found.begin(), found.end());
        }
        if (sources.empty()) continue;
        std::sort(sources.begin(), sources.end());
        sources.erase(std::unique(sources.begin(), sources.end()),
                      sources.end());
        std::string cmd = "cd '" + g.root_s + "' && clang-tidy "
                          "-checks='-*,clang-analyzer-*,bugprone-*'";
        for (const auto& s : sources) cmd += " '" + s + "'";
        if (!std_arg.empty()) cmd += " --" + std_arg;
        std::string out;
        capture_cmd(cmd, out); // the exit is IGNORED: warnings are not fatal
        if (!out.empty()) std::fputs(out.c_str(), stdout);
    }
    return 0;
}

// THE SONAME ABI CHECK (V2.2) — compare the ABI the project's binaries
// ACTUALLY link against the ABI identity the versioned libs ACTUALLY
// carry. Both sides are read from the binaries — EVIDENCE OVER DECLARATION
// (the soname override rides the evidence automatically, never a
// re-derivation). The evidence tool is the platform's own: readelf -d on
// ELF (NEEDED / SONAME), otool on Mach-O (LC_LOAD_DYLIB / install_name).
// A stale ABI link — a consumer whose recorded dep disagrees with the
// library's current identity (NEEDED libfoo.so.1, but the lib now carries
// libfoo.so.2) — warns BY NAME. The check is a diagnosis on top of the
// product: warnings only, never fatal. Probe-gated (no readelf AND no
// otool — a host with neither — skips honestly); no versioned lib means
// no scan (the common case stays fast and silent).
namespace {

// readelf -d's dynamic entries for one tag: every bracketed name on the
// (NEEDED) lines / the one (SONAME) name. Total: the empty set on no
// answer (readelf fails, file missing, entry absent) — never a fabrication.
std::vector<std::string> readelf_dynamic_entries(const std::string& file,
                                                 const std::string& tag) {
    std::vector<std::string> entries;
    std::string text;
    if (capture_cmd("readelf -d '" + file + "' 2>/dev/null", text) != 0)
        return entries;
    const std::string marker = "(" + tag + ")";
    size_t pos = 0;
    while ((pos = text.find(marker, pos)) != std::string::npos) {
        pos += marker.size();
        const size_t open = text.find('[', pos);
        if (open == std::string::npos) break;
        const size_t close = text.find(']', open);
        if (close == std::string::npos) break;
        entries.push_back(text.substr(open + 1, close - open - 1));
    }
    return entries;
}

// The Mach-O channel — otool's answers to the same two questions.
// otool -D <lib>: the install_name (the dylib's ABI identity), riding the
// line after the "<file>:" header. Total: empty on no answer.
std::vector<std::string> otool_install_names(const std::string& file) {
    std::vector<std::string> entries;
    std::string text;
    if (capture_cmd("otool -D '" + file + "' 2>/dev/null", text) != 0)
        return entries;
    const size_t nl = text.find('\n');
    if (nl == std::string::npos) return entries;
    std::string name = text.substr(nl + 1);
    const size_t eol = name.find('\n');
    if (eol != std::string::npos) name = name.substr(0, eol);
    if (!name.empty()) entries.push_back(name);
    return entries;
}

// otool -l <bin>: every LC_LOAD_DYLIB's recorded name — the consumer's
// NEEDED-equivalent. The "name X (offset N)" line rides inside the
// command's own block; a name beyond the next "Load command" marker
// belongs to someone else and is never claimed. Total: empty on no
// answer — never a fabrication.
std::vector<std::string> otool_load_dylibs(const std::string& file) {
    std::vector<std::string> entries;
    std::string text;
    if (capture_cmd("otool -l '" + file + "' 2>/dev/null", text) != 0)
        return entries;
    size_t pos = 0;
    const std::string cmd = "LC_LOAD_DYLIB";
    while ((pos = text.find(cmd, pos)) != std::string::npos) {
        pos += cmd.size();
        const size_t name = text.find("name ", pos);
        const size_t block_end = text.find("Load command", pos);
        if (name == std::string::npos ||
            (block_end != std::string::npos && name > block_end))
            continue; // no name in this block — never a fabrication
        const size_t start = name + 5;
        size_t end = text.find(" (offset", start);
        if (end == std::string::npos) end = text.find('\n', start);
        if (end == std::string::npos) break;
        entries.push_back(text.substr(start, end - start));
    }
    return entries;
}

// The family match rides the BASENAME: ELF entries are bare sonames;
// Mach-O entries carry the @rpath/ (or @loader_path/, or an absolute
// path) prefix — the ABI identity lives in the file name.
std::string dylib_basename(const std::string& n) {
    const size_t slash = n.find_last_of('/');
    return slash == std::string::npos ? n : n.substr(slash + 1);
}

} // namespace

void check_abi_consistency(const project_generation& g) {
    // The probe gate: the ELF host rides readelf, the Mach-O host rides
    // otool — same diagnosis, each platform's own evidence tool. A host
    // with neither skips honestly.
    const bool elf = have_command("readelf");
    const bool macho = !elf && have_command("otool");
    if (!elf && !macho) return;
    const auto& m = g.manifest;

    // The versioned libraries: the family prefix (lib<name>.so) + the ABI
    // identity they ACTUALLY carry (read from the real .so). An unreadable
    // or missing .so skips the lib honestly — never a false warning.
    struct VersionedLib {
        std::string family;   // "lib<name>.so"
        std::string name;     // the target name (the warning names it)
        std::string soname;   // the embedded identity, e.g. "libmathlib.so.2"
    };
    std::vector<VersionedLib> libs;
    for (const auto& tgt : m.targets) {
        if (tgt.type != "lib" || tgt.linkage != "shared" ||
            tgt.shared_version.empty())
            continue;
        const std::string real = g_build_prefix + "/bin/lib" + tgt.name +
                                 ".so." + tgt.shared_version;
        const auto sons = elf ? readelf_dynamic_entries(real, "SONAME")
                              : otool_install_names(real);
        if (sons.empty()) continue;
        libs.push_back(
            VersionedLib{"lib" + tgt.name + ".so", tgt.name, sons.front()});
    }
    if (libs.empty()) return; // no versioned lib: the common case stays fast

    // The consumers: every app/test binary. Each recorded dep is compared
    // against every versioned family; a disagreement warns by name, naming
    // BOTH ABI identities (the stale one the consumer carries, the current
    // one the library provides).
    for (const auto& tgt : m.targets) {
        if (tgt.type != "app" && tgt.type != "test") continue;
        const std::string bin = g_build_prefix + "/bin/" + tgt.name;
        const auto consumer_entries =
            elf ? readelf_dynamic_entries(bin, "NEEDED")
                : otool_load_dylibs(bin);
        for (const auto& n : consumer_entries) {
            const std::string nb = dylib_basename(n);
            for (const auto& lib : libs) {
                const std::string lb = dylib_basename(lib.soname);
                const bool in_family =
                    nb == lib.family ||
                    (nb.size() > lib.family.size() &&
                     nb.compare(0, lib.family.size(), lib.family) == 0 &&
                     nb[lib.family.size()] == '.');
                if (in_family && nb != lb)
                    std::fprintf(stderr,
                                 "vcpm: warning: ABI mismatch: %s links %s "
                                 "but %s provides %s\n",
                                 tgt.name.c_str(), nb.c_str(),
                                 lib.name.c_str(), lb.c_str());
            }
        }
    }
}

} // namespace vcpm::cli
