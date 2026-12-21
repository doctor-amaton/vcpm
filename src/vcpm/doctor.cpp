// src/vcpm/doctor.cpp — the doctor organ: the host-prerequisite report.
#include "vcpm/doctor.hpp"

#include <cstdio>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "vcpm/cli_state.hpp"
#include "vcpm/cli_util.hpp"
#include "vcpm/config.hpp"
#include "vcpm/hostdeps.hpp"
#include "vcpm/install.hpp"
#include "vcpm/lockfile.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/resolution.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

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

    // THE CHANNEL-INDEPENDENCE LAW, ON THE DOOR — the generated
    // .dependencies/vcpkg.json must never carry a non-vcpkg-channel dep name
    // as a port. install erases the prebuilt channel (resolve_prebuilt_deps)
    // and the sdk deps before the wire; doctor authors the SAME wire, so it
    // erases them here too. Doctor fetches NOTHING — a prebuilt dep needs no
    // host compile and an sdk dep is the vendor's jurisdiction, so neither is
    // part of the graph the dry-run oracle inspects. (path/git deps never
    // reach this point: resolve_git_deps lowered them to path-kind and
    // merge_path_deps consumed them above.)
    for (auto it = merged.deps.begin(); it != merged.deps.end();) {
        if (it->second.source_kind == "prebuilt" ||
            it->second.source_kind == "sdk") {
            it = merged.deps.erase(it);
        } else {
            ++it;
        }
    }

    // THE CHANNEL DECISION (V2.3): the SAME decision the install rides
    // (channel_policy::decide, driven by the .vcpmrc resolution section), but
    // doctor NEVER prompts (no accessor, tty=false) — an "ask" dep falls back
    // per config. The set feeds the generated-manifest writer below (ONE
    // CHANNEL LAW, never two that drift); the provenance report mirrors it.
    auto pol_result =
        vcpm::channel_policy::load((fs::path(root_s) / ".vcpmrc").string());
    if (!pol_result.ok) {
        for (const auto& e : pol_result.errors)
            std::fprintf(stderr, "vcpm: error: %s\n", e.message.c_str());
        return 1;
    }
    std::set<std::string> system_channel;
    for (const auto& kv : merged.deps) {
        if (!kv.second.source_kind.empty()) continue; // own channel
        if (!kv.second.libs.empty() || !kv.second.features.empty()) continue;
        std::string err;
        const std::string ch = vcpm::channel_policy::decide(
            pol_result.r, kv.first, host_pkg_config_resolves(kv.first),
            g_use_vcpkg, /*stdin_is_tty=*/false, /*ci=*/false, {}, err);
        if (ch == "system") system_channel.insert(kv.first);
    }

    // THE PROVENANCE REPORT (V2.2-R1): the per-dep channel + version — the
    // DECLARED set (the manifest's own deps; std::map order — deterministic),
    // each dep's channel resolved the SAME WAY the install path resolves it
    // (one channel, never two). A report, not a resolver: nothing fetched.
    if (!vr.manifest.deps.empty()) {
        std::printf("vcpm: dep provenance:\n");
        for (const auto& kv : vr.manifest.deps)
            std::printf("  %s\n",
                        dep_provenance(kv.first, kv.second, lock_model,
                                       pol_result.r)
                            .c_str());
    }

    fs::create_directories(deps_dir, ec);
    if (!write_generated_vcpkg_manifest(merged, deps_dir, lock_model.deps,
                                        system_channel)) {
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

}  // namespace vcpm::cli
