// src/vcpm/hostdeps.hpp — the knowledge table: graph features in, host
// prerequisites out.
//
// WHY THIS FILE EXISTS: vcpkg intentionally
// does NOT model OS-level packages in vcpkg.json. A top-level port HIDES its
// transitive host build requirements — sdl3 silently pulls libx11 → libxcb →
// pthread-stubs → vcpkg-make (GNU Autotools), which needs autoconf-archive's
// AX_CHECK_COMPILE_FLAG macro plus libtool and X11/OpenGL headers. Scraping m4
// stderr mid-build is fragile; resolving the full plan up front and probing the
// host is the honest path.
//
// THE TABLE IS THE KNOWLEDGE. Every entry maps:
//   triggers  — bare vcpkg port names that, when present in the RESOLVED plan,
//              demand this capability (graph-driven, never blanket).
//   checks    — the host facts that satisfy the capability (all must hold).
//   suggestions — the distro-specific one-liner per package manager.
// Zero product knowledge leaks into the user-facing vcpm.json schema: the table
// lives HERE, data-driven, and `systemDependencies` lets a project
// ADD to it, never redefine it.
//
// Pure + header-only, like json.hpp / manifest.hpp / ninja.hpp: resolve() is a
// total function over the plan; probing (running the checks) lives elsewhere.
#pragma once

#include <sys/wait.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace vcpm::hostdeps {

// One probe check — the smallest verifiable host fact. The prober
// interprets Kind against the real host; tests stub the host, not this.
struct Check {
    enum class Kind {
        Command,        // `command -v <name>` for every name
        PkgConfigModule,// `pkg-config --exists <name>` for every name
        PythonModule,   // `python3 -c "import <names...>"`
        PerlModule,     // `perl -M<name> -e 1` for every name
        AclocalMacro,   // <name> present in `$(aclocal --print-ac-dir)`
    };
    Kind kind = Kind::Command;
    std::string label;               // human-readable, shown by `vcpm doctor`
    std::vector<std::string> names;  // commands / modules / macro files
};

// A host capability: a named set of host facts, triggered by graph features.
struct Capability {
    std::string name;                          // "autotools", "x11-gl", ...
    std::string summary;                         // one-liner for the report
    std::vector<std::string> triggers;            // bare port names → this cap
    std::vector<Check> checks;                    // all must hold to satisfy
    std::map<std::string, std::string> suggestions; // pm -> install fragment
};

// The knowledge table, in report order. This is the ONLY place product knowledge
// about host prerequisites lives; everything else reads it.
inline const std::vector<Capability>& knowledge_table() {
    static const std::vector<Capability> table = {
        {
            "autotools",
            "GNU Autotools + autoconf-archive macros (vcpkg-make ports)",
            {"vcpkg-make"},
            {
                {Check::Kind::Command, "autoconf, automake, aclocal, libtoolize,"
                                        " m4, make on PATH",
                 {"autoconf", "automake", "aclocal", "libtoolize", "m4", "make"}},
                {Check::Kind::AclocalMacro,
                 "ax_check_compile_flag.m4 in the aclocal dir",
                 {"ax_check_compile_flag.m4"}},
            },
            {
                {"apt", "autoconf automake libtool autoconf-archive"},
                {"dnf", "autoconf automake libtool autoconf-archive"},
                {"pacman", "autoconf automake libtool autoconf-archive"},
                {"brew", "autoconf automake libtool autoconf-archive"},
            },
        },
        {
            "x11-gl",
            "X11 / OpenGL headers (windowing & GPU ports on Linux)",
            {"sdl3", "sdl2", "glfw3", "freeglut", "qtbase"},
            {
                {Check::Kind::PkgConfigModule, "x11 + gl via pkg-config",
                 {"x11", "gl"}},
            },
            {
                {"apt", "libx11-dev libxext-dev libxrandr-dev libxcursor-dev"
                        " libxi-dev libxkbcommon-dev libwayland-dev"
                        " libgl1-mesa-dev"},
                {"dnf", "libX11-devel libXext-devel libXrandr-devel"
                        " libXcursor-devel libXi-devel libxkbcommon-devel"
                        " mesa-libGL-devel wayland-devel"},
                {"pacman", "libx11 libxext libxrandr libxcursor libxi"
                           " libxkbcommon wayland mesa"},
                {"brew", "pkg-config sdl2"},
            },
        },
        {
            "perl-core",
            "Perl core modules (openssl's Configure)",
            {"openssl"},
            {
                {Check::Kind::PerlModule, "perl IPC::Cmd + FindBin",
                 {"IPC::Cmd", "FindBin"}},
            },
            {
                {"apt", "perl"},
                {"dnf", "perl"},
                {"pacman", "perl"},
                {"brew", "perl"},
            },
        },
        {
            "python-build",
            "Python build backend (meson / codegen ports)",
            {"vcpkg-tool-meson", "harfbuzz", "glib", "gstreamer", "angle",
             "skia"},
            {
                {Check::Kind::PythonModule, "python3 setuptools + venv",
                 {"setuptools", "venv"}},
            },
            {
                {"apt", "python3-setuptools python3-venv"},
                {"dnf", "python3-setuptools"},
                {"pacman", "python-setuptools"},
                {"brew", "python"},
            },
        },
        {
            "bison-flex",
            "Parser generators (grammar-heavy ports)",
            {"mesa", "angle", "doxygen", "graphviz", "postgresql"},
            {
                {Check::Kind::Command, "bison + flex on PATH", {"bison", "flex"}},
            },
            {
                {"apt", "bison flex"},
                {"dnf", "bison flex"},
                {"pacman", "bison flex"},
                {"brew", "bison flex"},
            },
        },
    };
    return table;
}

// Resolve a resolved plan (bare port names) to the capabilities it demands.
// Total: a port that triggers nothing (fmt) contributes no capability; a port
// that triggers several (angle) contributes each, once. Table order is the
// report order — deterministic, never first-match-wins.
inline std::vector<Capability>
resolve(const std::vector<std::string>& plan_ports) {
    std::vector<std::string> ports = plan_ports;
    std::sort(ports.begin(), ports.end());
    ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
    const auto in_plan = [&ports](const std::string& name) {
        return std::binary_search(ports.begin(), ports.end(), name);
    };
    std::vector<Capability> out;
    for (const auto& cap : knowledge_table()) {
        for (const auto& trigger : cap.triggers) {
            if (in_plan(trigger)) {
                out.push_back(cap);
                break; // one copy per capability, however many triggers match
            }
        }
    }
    return out;
}

// Extract the bare port names from a `vcpkg install --dry-run` plan — the ONLY
// manifest-aware oracle (`--x-json` does not exist for
// install; `depend-info` hard-rejects per-port args in manifest mode; only the
// dry-run honours the manifest's feature selection, e.g. libavif[dav1d]).
//
// The plan's package lines carry an indent, an optional "* " marker, then
// `name[features]:triplet@version#portver`; prose headers start at column 0
// with a capital. We read names off the vcpkg package-name law the codebase
// already enforces ([a-z0-9-]+, lowercase), anchored at the start of the
// trimmed line and requiring the `:triplet` (or `[features]`) separator — so
// prose can never masquerade as a package. Total: any input yields a
// deduplicated name list; never throws.
inline std::vector<std::string> parse_plan(const std::string& text) {
    std::vector<std::string> names;
    const auto is_name_char = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    };
    const size_t n = text.size();
    size_t pos = 0;
    while (pos <= n) {
        // One line: [pos, line_end), where line_end is the next '\n' or end.
        const size_t eol = text.find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? n : eol;
        size_t i = pos;
        // Leading whitespace (spaces / tabs / stray CR).
        while (i < line_end &&
               (text[i] == ' ' || text[i] == '\t' || text[i] == '\r')) {
            ++i;
        }
        // Optional "* " marker — the "will be modified" annotation.
        if (i < line_end && text[i] == '*') {
            ++i;
            while (i < line_end && (text[i] == ' ' || text[i] == '\t')) ++i;
        }
        // A package line begins with a vcpkg package name ([a-z0-9-]+, never
        // starting with '-'), followed by the triplet separator ':' or a
        // feature list '['. Prose headers start with a capital or a space and
        // never satisfy this, so they cannot masquerade as packages.
        const size_t start = i;
        while (i < line_end && is_name_char(text[i])) ++i;
        if (i > start && i < line_end) {
            const char sep = text[i];
            const char first = text[start];
            const bool name_ok = (first >= 'a' && first <= 'z') ||
                                (first >= '0' && first <= '9');
            if (name_ok && (sep == ':' || sep == '[')) {
                names.push_back(text.substr(start, i - start));
            }
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

// The host's package manager, detected by probing PATH. Unknown is honest: a
// hermetic environment gets no suggestion, never a fabricated one.
enum class PkgManager { Unknown, Apt, Dnf, Pacman, Brew, Winget };

// Detect the host's package manager. Probes `command -v <pm>` for each known
// manager — the same mechanism have_command uses — so a test that controls PATH
// controls exactly what detection sees. Native distro managers (apt/dnf/pacman)
// are probed before user-level ones (brew/winget): a box holding both apt and
// brew is managed by apt, because that is what actually installs system packages.
inline PkgManager detect_package_manager() {
    static const struct {
        const char* cmd;
        PkgManager pm;
    } order[] = {
        {"apt", PkgManager::Apt},       {"dnf", PkgManager::Dnf},
        {"pacman", PkgManager::Pacman}, {"brew", PkgManager::Brew},
        {"winget", PkgManager::Winget},
    };
    for (const auto& entry : order) {
        const std::string cmd =
            std::string("command -v ") + entry.cmd + " >/dev/null 2>&1";
        const int status = std::system(cmd.c_str());
        if (status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            return entry.pm;
        }
    }
    return PkgManager::Unknown;
}

// The distro-specific install fragment for a capability on a given manager, or
// empty when the table has no entry for that pairing (e.g. winget on the POSIX
// autotools capability — Windows rides MSYS2, not winget). Total: never throws.
inline std::string suggest_for(PkgManager pm, const Capability& cap) {
    std::string key;
    switch (pm) {
    case PkgManager::Apt: key = "apt"; break;
    case PkgManager::Dnf: key = "dnf"; break;
    case PkgManager::Pacman: key = "pacman"; break;
    case PkgManager::Brew: key = "brew"; break;
    case PkgManager::Winget: key = "winget"; break;
    case PkgManager::Unknown: break;
    }
    if (key.empty()) return "";
    const auto it = cap.suggestions.find(key);
    return it == cap.suggestions.end() ? std::string() : it->second;
}

// Build the shell command that verifies one check. The command exits 0 iff the
// host fact holds. This is where "meaning" (a Check) becomes "flags" (a shell
// pipeline) — the same semantics-in/flags-out law the ninja emitter lives by.
inline std::string check_command(const Check& check) {
    using K = Check::Kind;
    switch (check.kind) {
    case K::Command: {
        std::string cmd;
        for (const auto& name : check.names) {
            if (!cmd.empty()) cmd += " && ";
            cmd += "command -v '" + name + "' >/dev/null 2>&1";
        }
        return cmd.empty() ? "false" : cmd;
    }
    case K::PkgConfigModule: {
        std::string cmd;
        for (const auto& mod : check.names) {
            if (!cmd.empty()) cmd += " && ";
            cmd += "pkg-config --exists '" + mod + "'";
        }
        return cmd.empty() ? "false" : cmd;
    }
    case K::PythonModule: {
        std::string imports;
        for (const auto& mod : check.names) {
            if (!imports.empty()) imports += ", ";
            imports += mod;
        }
        return "python3 -c 'import " + imports + "'";
    }
    case K::PerlModule: {
        std::string cmd = "perl";
        for (const auto& mod : check.names) cmd += " -M" + mod;
        return cmd + " -e 1";
    }
    case K::AclocalMacro: {
        std::string cmd;
        for (const auto& macro : check.names) {
            if (!cmd.empty()) cmd += " && ";
            // A macro is available to aclocal iff it sits in the system macro
            // dir ($(aclocal --print-ac-dir)) OR in any ACLOCAL_PATH entry
            // (colon-separated). The prober answers "will the build find it?",
            // not "is the distro package installed?" — so a user-level
            // ACLOCAL_PATH workaround counts. The subshell isolates the IFS
            // manipulation per macro; the quoted command substitution survives
            // IFS=':' untouched, while unquoted $ACLOCAL_PATH splits on colons.
            cmd += "( IFS=\":\"; for d in \"$(aclocal --print-ac-dir)\" "
                   "$ACLOCAL_PATH; do test -f \"$d/" +
                   macro + "\" && exit 0; done; exit 1 )";
        }
        return cmd.empty() ? "false" : cmd;
    }
    }
    return "false";
}

// Run one check against the real host. Returns true iff the host fact holds.
// The command runs through /bin/sh inheriting the process environment, so a
// test that controls PATH controls exactly what the prober sees.
inline bool run_check(const Check& check) {
    const std::string cmd = check_command(check);
    const int status = std::system(cmd.c_str());
    return (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) == 0 : false;
}

// Probe a capability: every check must hold. Collects the labels of the failing
// checks into `failing` (empty when satisfied). Pure over the host it observes.
inline bool probe_capability(const Capability& cap,
                             std::vector<std::string>& failing) {
    failing.clear();
    bool ok = true;
    for (const auto& check : cap.checks) {
        if (!run_check(check)) {
            ok = false;
            failing.push_back(check.label);
        }
    }
    return ok;
}

// The package manager's canonical key — the same string the knowledge table's
// suggestions map is keyed by — or "unknown" when none was detected. Rendered by
// the report, never guessed at by the caller.
inline std::string pm_name(PkgManager pm) {
    switch (pm) {
    case PkgManager::Apt: return "apt";
    case PkgManager::Dnf: return "dnf";
    case PkgManager::Pacman: return "pacman";
    case PkgManager::Brew: return "brew";
    case PkgManager::Winget: return "winget";
    case PkgManager::Unknown: break;
    }
    return "unknown";
}

// --- systemDependencies — the project-declared host requirements ---------

// One host requirement declared in the project's vcpm.json
// `systemDependencies`. Two shapes, one type — the discriminator is `packages`:
//   - capability form: name is a knowledge-table capability; packages is empty.
//     Probed through the capability's checks, like any graph-triggered one.
//   - object form: name is the project's logical label; packages maps a
//     package-manager key (apt/dnf/pacman/brew/winget) to that manager's
//     package name. Probed through the DETECTED manager's installed-query;
//     an entry whose key is absent on the host is silently skipped.
struct sysdep {
    std::string name;
    std::map<std::string, std::string> packages; // pm key -> package name
};

// The knowledge table's capability names, in table order — the vocabulary the
// schema validates string entries against (a string entry
// must name a known capability, or die at parse time).
inline std::vector<std::string> capability_names() {
    std::vector<std::string> names;
    for (const auto& cap : knowledge_table()) names.push_back(cap.name);
    return names;
}

inline bool is_known_capability(const std::string& name) {
    for (const auto& cap : knowledge_table())
        if (cap.name == name) return true;
    return false;
}

// Lookup for the preflight composition; nullptr when the table holds no such
// capability (unreachable through validate(), total anyway).
inline const Capability* find_capability(const std::string& name) {
    for (const auto& cap : knowledge_table())
        if (cap.name == name) return &cap;
    return nullptr;
}

// The canonical package-manager keys, in probe order (native before user-level)
// — the same strings object-form entries key their package names by.
inline std::vector<std::string> pm_key_names() {
    return {"apt", "dnf", "pacman", "brew", "winget"};
}

inline bool is_known_pm_key(const std::string& key) {
    const auto keys = pm_key_names();
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

// The installed-query one-liner for one package of one manager: exits 0 iff the
// package IS installed. pacman -Q and rpm -q are exit-code honest; dpkg-query's
// exit code is not (it 0s on any KNOWN package, including config-files
// remnants), so its Status field is matched exactly; brew/winget are
// best-effort — the Unknown path ("false") is the honest one.
inline std::string pm_installed_command(PkgManager pm, const std::string& pkg) {
    switch (pm) {
    case PkgManager::Apt:
        return "dpkg-query -W -f='${Status}' '" + pkg +
               "' 2>/dev/null | grep -qxF 'install ok installed'";
    case PkgManager::Dnf:
        return "rpm -q '" + pkg + "' >/dev/null 2>&1";
    case PkgManager::Pacman:
        return "pacman -Q '" + pkg + "' >/dev/null 2>&1";
    case PkgManager::Brew:
        return "brew list --formula '" + pkg + "' >/dev/null 2>&1";
    case PkgManager::Winget:
        return "winget list --id '" + pkg + "' --exact >/dev/null 2>&1";
    case PkgManager::Unknown:
        break;
    }
    return "false";
}

// The file-owner query one-liner for one file, per manager: the
// elevation-free "who provides this file" question (V2.2-R2's .pc bridge).
// pacman -Qo / dpkg -S / rpm -qf answer it; rpm's query carries --qf
// %{NAME} so the answer is the bare package name (no NEVRA parsing). brew
// and winget have no file-owner query, and Unknown never probes — the
// honest absence ("") is the degrade, never a fabrication.
inline std::string pm_file_owner_command(PkgManager pm,
                                         const std::string& file) {
    switch (pm) {
    case PkgManager::Apt:
        return "dpkg -S '" + file + "' 2>/dev/null";
    case PkgManager::Dnf:
        return "rpm -qf --qf '%{NAME}' '" + file + "' 2>/dev/null";
    case PkgManager::Pacman:
        return "pacman -Qo '" + file + "' 2>/dev/null";
    case PkgManager::Brew:
    case PkgManager::Winget:
    case PkgManager::Unknown:
        break;
    }
    return "";
}

// The install command one-liner for a package list, per manager (V2.3-R2):
// the exact, copy-pasteable command the user runs to install them. THE PM LAW,
// suggest-only — the QUERY side is elevation-free and vcpm runs it freely (the
// probes already do); the INSTALL side needs root, so vcpm NEVER runs it, it
// only prints this and leaves execution to the user. System managers carry
// sudo; user-level ones (brew) do not. An empty package list or an Unknown
// manager degrades to "" — the honest absence, never a fabricated command.
inline std::string pm_install_command(PkgManager pm,
                                      const std::string& packages) {
    if (packages.empty()) return "";
    switch (pm) {
    case PkgManager::Apt:
        return "sudo apt install " + packages;
    case PkgManager::Dnf:
        return "sudo dnf install " + packages;
    case PkgManager::Pacman:
        return "sudo pacman -S " + packages;
    case PkgManager::Brew:
        return "brew install " + packages;
    case PkgManager::Winget:
        return "winget install " + packages;
    case PkgManager::Unknown:
        break;
    }
    return "";
}

// Probe one object-form entry through the real host: the detected manager's
// installed-query, observed through whatever PATH the process sees. Unknown PM
// never probes — nothing is fabricated.
inline bool pm_is_installed(PkgManager pm, const std::string& pkg) {
    if (pm == PkgManager::Unknown) return false;
    const std::string cmd = pm_installed_command(pm, pkg);
    const int status = std::system(cmd.c_str());
    return (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) == 0
                                              : false;
}

// One host prerequisite the host does NOT satisfy, paired with the distro-specific
// install fragment for the detected package manager (empty when none is known).
struct Missing {
    std::string capability; // "autotools", "x11-gl", ...
    std::string suggestion; // one-liner install fragment, or "" when PM unknown
};

// The full preflight verdict over a dry-run plan: the detected package manager,
// the capabilities the host satisfies, and the ones it does not. Total, never
// throws — the verdict is data, and the CLI decides what to do with it.
struct PreflightReport {
    PkgManager pm = PkgManager::Unknown;
    std::vector<std::string> satisfied; // capability names passing every check
    std::vector<Missing> missing;       // capability names failing a check
};

// Compose the whole preflight from the dry-run plan text: parse → resolve →
// probe each triggered capability against the REAL host → split satisfied vs
// missing. The probing runs the genuine check_command()/run_check() path through
// whatever PATH the process sees, so a test that controls PATH controls the
// verdict — no injection seam, no mocked internals.
//
// `declared` carries the project's systemDependencies. Declared
// capabilities dedupe with graph-triggered ones (a name appears once, wherever
// it came from); object-form entries are probed through the detected manager's
// installed-query, and entries whose PM key is absent on the host are silently
// skipped. Graph-triggered capabilities lead; declared extras follow in
// declaration order — deterministic, never first-match-wins.
//
// `seeded` carries the probe cache's PASSING names (OS-key validated by
// the caller). A seeded name SUPPRESSES its probe — the cached verdict stands.
// Seeding never fabricates report entries: a seeded name materializes only when
// a current fact (graph trigger or declared sysdep) involves it.
inline PreflightReport
preflight_from_plan(const std::string& plan_text, PkgManager pm,
                    const std::vector<sysdep>& declared = {},
                    const std::vector<std::string>& seeded = {}) {
    PreflightReport report;
    report.pm = pm;
    std::vector<std::string> seen; // dedupe by name, first source wins
    auto claim = [&seen](const std::string& name) {
        if (std::find(seen.begin(), seen.end(), name) != seen.end())
            return false;
        seen.push_back(name);
        return true;
    };
    auto is_seeded = [&seeded](const std::string& name) {
        return std::find(seeded.begin(), seeded.end(), name) != seeded.end();
    };
    for (const auto& cap : resolve(parse_plan(plan_text))) {
        claim(cap.name); // resolve() already guarantees uniqueness
        std::vector<std::string> failing;
        if (is_seeded(cap.name) || probe_capability(cap, failing)) {
            report.satisfied.push_back(cap.name);
        } else {
            report.missing.push_back({cap.name, suggest_for(pm, cap)});
        }
    }
    for (const auto& s : declared) {
        if (!claim(s.name)) continue; // the graph already covered it
        if (s.packages.empty()) {
            // Capability form: probe the table's checks for this capability.
            const Capability* cap = find_capability(s.name);
            if (cap == nullptr) {
                // Unreachable through validate() (the schema rejects unknown
                // capabilities); fail-safe for totality: unverifiable ⇒ missing.
                report.missing.push_back({s.name, std::string()});
                continue;
            }
            std::vector<std::string> failing;
            if (is_seeded(s.name) || probe_capability(*cap, failing)) {
                report.satisfied.push_back(s.name);
            } else {
                report.missing.push_back({s.name, suggest_for(pm, *cap)});
            }
        } else {
            // Object form: the detected manager's installed-query decides.
            const auto it = s.packages.find(pm_name(pm));
            if (it == s.packages.end()) continue; // key absent on this host
            if (is_seeded(s.name) || pm_is_installed(pm, it->second)) {
                report.satisfied.push_back(s.name);
            } else {
                report.missing.push_back({s.name, it->second});
            }
        }
    }
    return report;
}

} // namespace vcpm::hostdeps