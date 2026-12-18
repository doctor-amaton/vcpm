// src/vcpm/toolchains.hpp — V14: cross-compilation toolchain profiles.
//
// The CLOSED schema of a --target toolchain file:
//   { triple, os, arch, vcpkg_triplet, cc, cxx, ar, sysroot, cflags,
//     ldflags, emulator, run_artifact_ext }
//
// The law of the shape:
//   - triple is REQUIRED and non-empty — it names the .build/<triple>/
//     layout, so it is the identity of the build, not decoration.
//   - at least one compiler (cc or cxx) must be declared non-empty — a
//     toolchain that names no compiler builds nothing, so it dies at
//     resolution, not at link time.
//   - every other field is optional; strings are strings (an empty string
//     means "not declared" — the same thing as absent), cflags/ldflags are
//     arrays of strings. Unknown fields die at parse, naming the field and
//     listing the known ones: the closed-schema law extends to the
//     toolchain axis.
//
// Builtin triples: the four names vcpm ships resolutions for (MILESTONES
// V14). Their compiler fields are SYNTHESIZED command names — a name is a
// promise, PATH is the judge: main.cpp probes every declared compiler and
// dies naming the missing one. The table carries names and platform words
// only; no flags, no paths, no product knowledge.
#pragma once

#include "json.hpp"

#include <cctype>
#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace vcpm::toolchains {

struct profile {
    std::string triple;         // required — names the build layout
    std::string os;             // "" = not declared (the probe fills it)
    std::string arch;           // "" = not declared (the probe fills it)
    std::string vcpkg_triplet;  // "" = not declared (V14-R4 consumes)
    std::string cc;             // C compiler command
    std::string cxx;            // C++ compiler command
    std::string ar;             // archiver command
    std::string sysroot;
    std::vector<std::string> cflags;
    std::vector<std::string> ldflags;
    std::string emulator;         // V14-R5: run/test launch prefix
    std::string run_artifact_ext;
};

struct parse_result {
    bool ok = false;
    profile prof;
    std::vector<json::error> errors; // empty iff ok — the totality law
};

// The builtin table: name -> the profile the platform's own naming implies.
// These are NAMES, not knowledge: every field here is a command name or a
// platform word the tool itself would report. apple-darwin's clang needs
// its -target flag synthesis to ride with the platform-support rung — the
// table ships the honest command names today.
inline bool lookup_builtin(std::string_view name, profile& out) {
    out = profile{};
    if (name == "x86_64-w64-mingw32") {
        out.triple = "x86_64-w64-mingw32";
        out.os = "windows";
        out.arch = "x86_64";
        out.cc = "x86_64-w64-mingw32-gcc";
        out.cxx = "x86_64-w64-mingw32-g++";
        out.ar = "x86_64-w64-mingw32-ar";
        out.vcpkg_triplet = "x64-mingw-static";
        return true;
    }
    if (name == "aarch64-linux-gnu") {
        out.triple = "aarch64-linux-gnu";
        out.os = "linux";
        out.arch = "aarch64";
        out.cc = "aarch64-linux-gnu-gcc";
        out.cxx = "aarch64-linux-gnu-g++";
        out.ar = "aarch64-linux-gnu-ar";
        out.vcpkg_triplet = "arm64-linux";
        return true;
    }
    if (name == "wasm32-emscripten") {
        out.triple = "wasm32-emscripten";
        out.os = "emscripten";
        out.arch = "wasm32";
        out.cc = "emcc";
        out.cxx = "em++";
        out.ar = "emar";
        out.vcpkg_triplet = "wasm32-emscripten";
        return true;
    }
    if (name == "aarch64-apple-darwin") {
        out.triple = "aarch64-apple-darwin";
        out.os = "macos";
        out.arch = "arm64";
        out.cc = "clang";
        out.cxx = "clang++";
        out.ar = "ar";
        out.vcpkg_triplet = "arm64-osx";
        return true;
    }
    out = profile{};
    return false;
}

// The compiler FAMILY is name-shaped law, mirroring the native probe's own
// ordering (probe_toolchain: gcc first, then clang): "clang" anywhere in a
// declared compiler name -> clang; the exact MSVC driver names -> msvc;
// everything else -> gcc. The msvc branch is plumbing for a future msvc-
// cross rung (its own failing test will demand it); today no builtin triple
// is msvc, so family only ever matters for flag spelling.
inline std::string infer_family(std::string_view cc, std::string_view cxx) {
    for (const std::string_view name : {cc, cxx})
        if (name.find("clang") != std::string_view::npos) return "clang";
    auto base = [](std::string_view n) {
        const std::size_t slash = n.find_last_of('/');
        return slash == std::string_view::npos ? n : n.substr(slash + 1);
    };
    for (const std::string_view name : {cc, cxx})
        if (base(name) == "cl" || base(name) == "cl.exe") return "msvc";
    return "gcc";
}

inline const std::vector<std::string>& builtin_triple_names() {
    static const std::vector<std::string> names = {
        "x86_64-w64-mingw32", "aarch64-linux-gnu", "wasm32-emscripten",
        "aarch64-apple-darwin"};
    return names;
}

// V22-R1: THE ENV-EXPANSION LAW — the Commander's ruling (2026-12-15): the
// USER installs the SDK; the maintainer READS the environment variable and
// passes it along to whoever needs it, without polluting the PATH. A
// toolchain profile's string fields carry "$VAR" / "${VAR}" references
// that expand against the environment AT PARSE TIME:
//   - "$" followed by [A-Za-z_] (or "${" + name + "}") = a reference;
//   - an UNSET variable is an honest death naming it (the caller's callback);
//   - a "$" with no name behind it is a LITERAL (never a death);
//   - single pass: no recursive expansion (a reference's value is verbatim).
// The sdks locator keeps its OWN law (V15-R3: ordered `env` names — the
// FIRST set defines the SDK root); this expansion is the profile's channel.
inline bool expand_env(std::string_view in, std::string& out,
                       const std::function<void(const std::string&)>& unset) {
    out.clear();
    std::size_t i = 0;
    while (i < in.size()) {
        const char c = in[i];
        if (c != '$') {
            out += c;
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        const bool braced = j < in.size() && in[j] == '{';
        if (braced) ++j;
        const std::size_t name_start = j;
        while (j < in.size() &&
               (in[j] == '_' || std::isalnum(static_cast<unsigned char>(in[j]))))
            ++j;
        const bool wellformed =
            j > name_start && (!braced || (j < in.size() && in[j] == '}'));
        if (!wellformed) {
            out += '$'; // a "$" with no name behind it is a literal
            ++i;
            continue;
        }
        const std::string name(in.substr(name_start, j - name_start));
        const char* val = std::getenv(name.c_str());
        if (val == nullptr) {
            unset(name);
            return false;
        }
        out += val;
        i = braced ? j + 1 : j;
    }
    return true;
}

// Parse + schema-validate a toolchain file in one total call. Never throws;
// every violation becomes a positional json::error; the CLI prints them and
// exits nonzero. The same totality law as manifest.hpp — same frontend,
// same diagnostic shape, different closed shape.
inline parse_result parse_profile_text(std::string_view text,
                                       std::string_view origin) {
    parse_result pr;
    auto parsed = json::parse(text, origin);
    if (!parsed.ok) {
        // Syntax died: the diagnostics ARE the report. No schema to walk.
        pr.errors = std::move(parsed.errors);
        return pr;
    }
    const auto& v = parsed.value;
    const std::string src_text(text);
    auto diagnose = [&](const nlohmann::json& at, std::string message) {
        json::error e;
        e.message = std::move(message);
        std::size_t line = 1, col = 1;
        json::detail::locate(src_text, at.start_pos(), line, col);
        e.line = line;
        e.col = col;
        pr.errors.push_back(std::move(e));
    };

    if (!v.is_object()) {
        diagnose(v, "toolchain file must be a JSON object");
        return pr;
    }

    auto check_string = [&](const char* field) {
        if (!v.contains(field)) return;
        const auto& el = v[field];
        if (!el.is_string()) {
            diagnose(el, "field \"" + std::string(field) +
                            "\" must be a string");
            return;
        }
        // V22-R1: the env-expansion law — "$VAR" / "${VAR}" expand against
        // the environment HERE, at parse time; unset = honest death naming
        // the variable (the position is the field's own).
        std::string s;
        if (!expand_env(el.get<std::string>(), s, [&](const std::string& name) {
                diagnose(el, "environment variable \"" + name +
                                 "\" is not set (toolchain profiles expand "
                                 "$VAR / ${VAR} against the environment)");
            }))
            return;
        if (std::string_view(field) == "triple")
            pr.prof.triple = s;
        else if (std::string_view(field) == "os")
            pr.prof.os = s;
        else if (std::string_view(field) == "arch")
            pr.prof.arch = s;
        else if (std::string_view(field) == "vcpkg_triplet")
            pr.prof.vcpkg_triplet = s;
        else if (std::string_view(field) == "cc")
            pr.prof.cc = s;
        else if (std::string_view(field) == "cxx")
            pr.prof.cxx = s;
        else if (std::string_view(field) == "ar")
            pr.prof.ar = s;
        else if (std::string_view(field) == "sysroot")
            pr.prof.sysroot = s;
        else if (std::string_view(field) == "emulator")
            pr.prof.emulator = s;
        else if (std::string_view(field) == "run_artifact_ext")
            pr.prof.run_artifact_ext = s;
    };

    auto check_string_array = [&](const char* field,
                                   std::vector<std::string>& into) {
        if (!v.contains(field)) return;
        const auto& arr = v[field];
        if (!arr.is_array()) {
            diagnose(arr, "field \"" + std::string(field) +
                            "\" must be an array of strings");
            return;
        }
        for (const auto& el : arr) {
            if (!el.is_string()) {
                diagnose(el, "field \"" + std::string(field) +
                                "\" entries must be strings");
            } else {
                // V22-R1: the array channel expands the same law.
                std::string s;
                if (!expand_env(el.get<std::string>(), s,
                                [&](const std::string& name) {
                                    diagnose(
                                        el,
                                        "environment variable \"" + name +
                                            "\" is not set (toolchain "
                                            "profiles expand $VAR / ${VAR})");
                                }))
                    continue;
                into.push_back(s);
            }
        }
    };

    // Closed-shape sweep FIRST: unknown fields are named, then the known
    // ones are type-checked. Validation recovers: every violation is
    // reported, not just the first.
    for (auto it = v.begin(); it != v.end(); ++it) {
        const std::string key = it.key();
        if (key == "triple" || key == "os" || key == "arch" ||
            key == "vcpkg_triplet" || key == "cc" || key == "cxx" ||
            key == "ar" || key == "sysroot" || key == "cflags" ||
            key == "ldflags" || key == "emulator" ||
            key == "run_artifact_ext")
            continue;
        diagnose(it.value(),
                 "unknown field \"" + key +
                     "\" in toolchain file (toolchain fields: triple, os, "
                     "arch, vcpkg_triplet, cc, cxx, ar, sysroot, cflags, "
                     "ldflags, emulator, run_artifact_ext)");
    }

    check_string("triple");
    check_string("os");
    check_string("arch");
    check_string("vcpkg_triplet");
    check_string("cc");
    check_string("cxx");
    check_string("ar");
    check_string("sysroot");
    check_string("emulator");
    check_string("run_artifact_ext");
    check_string_array("cflags", pr.prof.cflags);
    check_string_array("ldflags", pr.prof.ldflags);

    // The two requirements the shape itself demands — checked AFTER the
    // walk, so a file missing both dies naming both.
    if (pr.prof.triple.empty())
        diagnose(v, "toolchain file must declare a non-empty \"triple\" "
                    "(it names the .build/<triple>/ layout)");
    // V14-R3: the triple names a DIRECTORY (.build/<triple>/), so it is a
    // single path component by law — slashes and leading dots (escape
    // vectors) die at parse, naming the offending triple.
    if (!pr.prof.triple.empty() &&
        (pr.prof.triple.find('/') != std::string::npos ||
         pr.prof.triple.front() == '.'))
        diagnose(v, "triple \"" + pr.prof.triple +
                        "\" must be a single path component (no \"/\", no "
                        "leading \".\") — it names the .build/<triple>/ "
                        "layout, and the layout refuses escapes");
    // V14-R4: vcpkg_triplet names a directory under vcpkg_installed/ —
    // the same law as the triple: single path component, no escapes.
    if (!pr.prof.vcpkg_triplet.empty() &&
        (pr.prof.vcpkg_triplet.find('/') != std::string::npos ||
         pr.prof.vcpkg_triplet.front() == '.'))
        diagnose(v, "vcpkg_triplet \"" + pr.prof.vcpkg_triplet +
                        "\" must be a single path component (no \"/\", no "
                        "leading \".\") — it names vcpkg_installed/" +
                        pr.prof.vcpkg_triplet + "/, and the layout refuses "
                        "escapes");
    if (pr.prof.cc.empty() && pr.prof.cxx.empty())
        diagnose(v, "toolchain file must name at least one compiler "
                    "(\"cc\" or \"cxx\")");

    pr.ok = pr.errors.empty(); // the consistency law: ok iff no diagnostics
    return pr;
}

} // namespace vcpm::toolchains