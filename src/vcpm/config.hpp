// src/vcpm/config.hpp — V24-R2: CONFIG RESOLUTION, the shared loader.
//
// The Commander's stone tablet (MILESTONES.md §V24): machine-local settings
// (SDK paths, env vars — VULKAN_SDK, VITASDK, console SDKs) are DECLARED in
// vcpm.json's closed "config" block (R1) and RESOLVED here, in one shared
// precedence:
//   1. the process environment (entry.env) — NEVER overridden by .vcpmrc;
//   2. the local .vcpmrc (flat JSON {key: value}, parsed total via json.hpp);
//   3. the declared `default` — a leading `~` expands on PATH types only;
//   4. (R3+) the interactive prompt; R2's terminal step is the fail-fast
//      diagnostic naming the key, its env var, and .vcpmrc.
//
// THE HONEST-DEGRADE LAWS: a missing .vcpmrc is not an error (no answers
// yet, no error); an optional key that resolves nowhere is simply ABSENT
// (never empty-valued); `~` without HOME stays literal (no fabricated home);
// an EMPTY .vcpmrc file degrades to "no answers"; stale rc keys (entries
// removed from vcpm.json) are ignored — machine-local leftovers must not
// kill the build. A MALFORMED .vcpmrc is fatal and named: the answer book
// cannot be trusted when it does not parse.
//
// The env accessor is INJECTED (provenance over folklore): tests fake the
// environment; the resolver never calls getenv behind anyone's back. An
// empty env value means "unset" — the two are indistinguishable by contract.
//
// R3 adds the PROMPT step (step 4's other face): a required key that
// resolves nowhere prompts (the injected prompt_fn — the same no-sneakiness
// law as env), validates path existence BEFORE saving, persists the answer
// to a deterministic flat JSON .vcpmrc (merge, never clobber), and appends
// .vcpmrc to .gitignore append-once. NO PARTIAL TRUTH: a failed run
// persists NOTHING.
//
// R4 adds the INTERACTIVE GATE (resolve_interactive): prompting is a TTY
// privilege — non-TTY stdin, CI set (ANY non-empty value; over-blocking is
// safe, under-blocking is the crime), or --non-interactive -> the prompt
// NEVER fires; a required miss fail-fasts naming key, env var, and .vcpmrc.
#pragma once

#include "json.hpp"
#include "manifest.hpp"

#include <system_error>

#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace vcpm::config {

namespace fs = std::filesystem;

// One resolved config entry — the record the R6 consumers (V15 `sdks` env
// lookups, V14 toolchain path checks, V4-V8 plugin env payloads) will read.
// `source` is PROVENANCE (the house law): where the value came from —
// "env" | "vcpmrc" | "default".
struct resolved {
    std::string key;    // the config key, e.g. "vulkanSdk"
    std::string value;  // the resolved value (always a string on the wire)
    std::string source; // "env" | "vcpmrc" | "default"
};

// The loader's result. `ok` is false when a REQUIRED key could not resolve
// or the .vcpmrc is malformed; on failure `values` is EMPTY (no partial
// truth) and `errors` carries the diagnostics. json::error line/col are 0
// when the diagnostic is not parse-derived (the rc's own parse errors keep
// their real positions).
struct result {
    bool ok = false;
    std::vector<resolved> values;    // resolved entries only, sorted by key
    std::vector<json::error> errors; // empty iff ok
};

// The env accessor: the variable's value, or "" when unset.
using env_fn = std::function<std::string(const std::string&)>;

// The prompt accessor (R3): the entered value, or "" on decline/EOF. The
// entry rides the call — prompt text, type, and required flag are all there
// for the caller's UX. Injected, like env: no sneakiness on stdin either.
using prompt_fn = std::function<std::string(const manifest::config_entry&)>;

// Append-once hygiene (R3): ensure `line` appears in gitignore_path — create
// the file if absent, append if missing, leave untouched if present (never
// duplicating, never clobbering). A file not ending in a newline gets one
// before the append. EXACT-line matching: a commented entry ignores nothing.
// Returns true iff the file changed.
inline bool ensure_gitignored(const std::string& gitignore_path,
                              const std::string& line) {
    std::string text;
    std::error_code ec;
    if (fs::exists(gitignore_path, ec) && !ec) {
        std::ifstream in(gitignore_path, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        text = ss.str();
    }
    {
        std::istringstream lines(text);
        std::string ln;
        while (std::getline(lines, ln))
            if (ln == line) return false; // present — untouched
    }
    std::string addition;
    if (!text.empty() && text.back() != '\n') addition += "\n";
    addition += line + "\n";
    std::ofstream out(gitignore_path, std::ios::binary | std::ios::app);
    if (!out) return false;
    out << addition;
    return static_cast<bool>(out);
}

namespace detail {

// Expand a leading `~` (bare, or `~/...`) to HOME. `~user` is left alone —
// no passwd lookup, no guesswork. HOME unset degrades to the literal value
// (the honest law: never fabricate a home).
inline std::string expand_tilde(const std::string& value,
                                const env_fn& get_env) {
    if (value.size() < 2 || value[0] != '~') return value;
    if (value.size() > 1 && value[1] != '/') return value; // ~user: literal
    std::string home = get_env("HOME");
    if (home.empty()) return value;
    if (value.size() == 1) return home; // bare "~"
    return home + value.substr(1);      // "~/" -> HOME + "/rest"
}

// Deterministic rc write (R3): flat JSON, sorted keys, 2-space indent,
// trailing newline — same input, same bytes. The caller has already
// validated the file's shape (resolve() fails on a malformed rc before
// prompting); `merged` carries existing answers + the new ones.
inline bool write_rc(const std::string& path,
                     const std::map<std::string, std::string>& merged) {
    nlohmann::json obj;
    for (const auto& [k, v] : merged) obj[k] = v;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << obj.dump(2) << "\n";
    out.flush();
    return static_cast<bool>(out);
}

} // namespace detail

// The ONE shared loader. `entries` is the parsed "config" map (vcpm.json's
// closed block, already validated); `rc_path` is the .vcpmrc location (a
// missing file is an honest degrade); `get_env` is the injected env
// accessor; `prompt` is the injected prompt accessor (R3 — empty means no
// prompt step: the R2 fail-fast stands). Never throws — totality is the
// house law.
inline result resolve(
        const std::map<std::string, manifest::config_entry>& entries,
        const std::string& rc_path, const env_fn& get_env,
        const prompt_fn& prompt) {
    result r;

    // Step 0: read + parse the .vcpmrc ONCE (flat JSON, string values).
    // Missing file: honest degrade — the answer book simply has no answers.
    // Malformed file: fatal, named, positioned.
    std::map<std::string, std::string> rc;
    {
        std::error_code ec;
        if (fs::exists(rc_path, ec) && !ec) {
            std::ifstream in(rc_path, std::ios::binary);
            std::ostringstream ss;
            ss << in.rdbuf();
            const std::string text = ss.str();
            // An empty (or whitespace-only) rc degrades to "no answers" —
            // a touched-but-unfilled file is not a parse failure.
            if (text.find_first_not_of(" \t\r\n") != std::string::npos) {
                auto pr = json::parse(text, rc_path);
                if (!pr.ok) {
                    for (const auto& e : pr.errors)
                        r.errors.push_back(
                                json::error{e.line, e.col,
                                            rc_path + ": " + e.message});
                    return r; // !ok — the answer book cannot be trusted
                }
                if (!pr.value.is_object()) {
                    r.errors.push_back(json::error{
                            1, 1,
                            rc_path + ": expected a JSON object of {key: value}"});
                    return r;
                }
                for (auto& [k, v] : pr.value.items()) {
                    if (!v.is_string()) {
                        r.errors.push_back(json::error{
                                0, 0, rc_path + ": config key \"" + k +
                                        "\": expected a string value"});
                        return r;
                    }
                    rc[k] = v.get<std::string>();
                }
            }
        }
    }

    // Steps 1-3 per entry (std::map: sorted by key — deterministic output).
    std::vector<resolved> values;
    bool prompted_any = false;
    for (const auto& [key, entry] : entries) {
        std::string value = get_env(entry.env); // 1. env ALWAYS wins
        std::string source = "env";
        if (value.empty()) {
            auto it = rc.find(key); // 2. .vcpmrc (empty = no answer)
            if (it != rc.end() && !it->second.empty()) {
                value = it->second;
                source = "vcpmrc";
            }
        }
        if (value.empty()) {
            if (!entry.default_value.empty()) { // 3. declared default
                value = entry.default_value;
                if (entry.type == "path")
                    value = detail::expand_tilde(value, get_env);
                source = "default";
            }
        }
        if (value.empty() && entry.required && prompt) {
            // 4a. the prompt step (R3): a required key that resolves nowhere
            // prompts; the answer is validated (path existence BEFORE saving)
            // and persists (merge, never clobber).
            value = prompt(entry);
            if (value.empty()) {
                r.errors.push_back(json::error{0, 0,
                        "config key \"" + key +
                        "\": required, prompt declined (no value entered)"});
                continue;
            }
            if (entry.type == "path") {
                std::error_code pec;
                if (!fs::exists(value, pec)) {
                    r.errors.push_back(json::error{0, 0,
                            "config key \"" + key +
                            "\": prompted path does not exist: " + value});
                    continue;
                }
            }
            source = "prompt";
            prompted_any = true;
        }
        if (value.empty()) {
            // 4b. terminal step: fail-fast (required, no prompt) or ABSENT.
            if (entry.required)
                r.errors.push_back(json::error{0, 0,
                        "config key \"" + key + "\": required, but not set — " +
                        entry.env + " not in the environment, no \"" + key +
                        "\" entry in " + rc_path + ", no default declared"});
            continue;
        }
        values.push_back(resolved{key, value, source});
    }

    if (!r.errors.empty()) return r; // !ok — no partial truth, no persistence
    if (prompted_any) {
        // Persist the prompted answers: merge into the rc (never clobber),
        // then gitignore .vcpmrc append-once (the hygiene law rides the
        // persistence — a hand-written rc is never silently gitignored).
        auto merged = rc;
        for (const auto& v : values)
            if (v.source == "prompt") merged[v.key] = v.value;
        detail::write_rc(rc_path, merged);
        fs::path p(rc_path);
        ensure_gitignored((p.parent_path() / ".gitignore").string(),
                          p.filename().string());
    }
    r.ok = true;
    r.values = std::move(values);
    return r;
}

// The R2 contract: no prompt step — a required key that resolves nowhere
// fails fast (the 4-arg overload with an empty prompt).
inline result resolve(
        const std::map<std::string, manifest::config_entry>& entries,
        const std::string& rc_path, const env_fn& get_env) {
    return resolve(entries, rc_path, get_env, prompt_fn{});
}

// The interactive gate (R4): prompting is a TTY privilege. resolve_interactive
// prompts ONLY when all three hold: stdin is a TTY, CI is not set (ANY
// non-empty value — CI=1, CI=true, even CI=0: the safety direction is
// OVER-blocking, never under), and the caller passed no --non-interactive.
// Otherwise a required key that resolves nowhere fail-fasts with the R2
// diagnostic — vcpm NEVER blocks on input in CI. The gate is pure + injected;
// the R5 CLI wires isatty(fileno(stdin)) + the flag + the real stdin prompt.
inline result resolve_interactive(
        const std::map<std::string, manifest::config_entry>& entries,
        const std::string& rc_path, const env_fn& get_env,
        const prompt_fn& prompt, bool stdin_is_tty, bool non_interactive) {
    const bool ci = !get_env("CI").empty(); // any non-empty value = CI
    if (stdin_is_tty && !ci && !non_interactive)
        return resolve(entries, rc_path, get_env, prompt);
    return resolve(entries, rc_path, get_env); // the gate says no: never blocks
}

} // namespace vcpm::config