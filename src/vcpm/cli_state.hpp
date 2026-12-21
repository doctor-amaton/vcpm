// src/vcpm/cli_state.hpp — vcpm's shared CLI state.
//
// The mutable, CLI-level state every translation unit needs: the resolved
// target axis, the build-tree prefix, and the per-invocation switches.
// C++20 `inline` variables — one definition across all TUs, no extern
// plumbing, no linker games.
#pragma once

#include <string>

#include "vcpm/toolchains.hpp"

// The resolved target axis: g_target_axis marks a non-native axis active;
// g_target carries the profile.
inline bool g_target_axis = false;
inline vcpm::toolchains::profile g_target;

// Per-invocation switches and lanes.
inline bool g_system_deps = false; // --system-deps: host pkg-config, no vcpkg
inline bool g_use_vcpkg = false;   // --use-vcpkg: force the vcpkg channel,
                                   // zero prompts (the CI/docker escape hatch;
                                   // mutually exclusive with --system-deps)
inline bool g_respect_env = false; // --respect-env / VCPM_DISTRO_MODE=1
inline bool g_offline = false;     // --offline: resolve from vendor dirs
inline std::string g_vendor_dir;   // the --offline vendor directory
inline std::string g_sanitize;     // --sanitize=asan|ubsan|tsan
inline bool g_lto = false;         // --lto
inline bool g_coverage = false;    // --coverage
inline bool g_lint = false;        // --lint (clang-tidy post-pass)

// The build tree's home: ".build" natively, ".build/<triple>" under the axis.
inline std::string g_build_prefix = ".build";