// src/vcpm/channel_policy.hpp — THE CHANNEL POLICY (V2.3).
//
// WHICH CHANNEL RESOLVES EACH DEP — the answer book's resolution section.
// The wire key is "resolution" (NOT "policy": the license-gate confusion the
// Commander's ruling defused — vcpm already ships licensePolicy, and a bare
// "policy" beside it reads as copyleft gating; this section has NOTHING to do
// with licensing). The shape, held in .vcpmrc:
//
//   { "resolution": {
//        "default": "ask" | "vcpkg" | "system",
//        "deps":    { "<dep>": "ask" | "vcpkg" | "system" } } }
//
// THE PRECEDENCE (one decision, every consumer):
//   --use-vcpkg flag  >  per-dep entry  >  global default  >  system-first.
//   "vcpkg" rides the vcpkg channel; "system" rides the host's pkg-config
//   (and DIES naming the dep when the host cannot resolve it — the policy is
//   explicit, the reality is not, and a silent fall-through is a lie); an
//   absent policy rides the V2.2 system-first default (host resolves ->
//   system, else vcpkg).
//
// THE ASK FLOWS: "ask" prompts ONLY when stdin is a TTY, CI is unset, and a
// prompt accessor is supplied (the V24 interactive gate, byte for byte). The
// answer decides (s/system | v/vcpkg); a decline, EOF, or an invalid answer
// falls back per config — the global default, else the system-first default.
// A non-interactive run NEVER hangs: non-TTY, CI set, or no accessor -> the
// fallback stands, the prompt never fires.
//
// THE LOADER IS TOTAL (the house law): it never throws. A missing or empty
// .vcpmrc is the honest degrade (no answers yet, the system-first default);
// a malformed file, a non-object section, an unknown member, or an unknown
// policy value is a named diagnostic — the answer book cannot be trusted when
// it does not parse, and the closed domain is named at the point of death.
//
// The probe + prompt are INJECTED (provenance over folklore): the caller
// probes the host and wires the real stdin; tests fake both. No sneakiness.
#pragma once

#include "json.hpp"

#include <system_error>

#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace vcpm::channel_policy {

namespace fs = std::filesystem;

// The closed domain of a policy value. The spec's own words: ask | vcpkg |
// system. An unknown member dies naming it AND the domain.
inline bool is_valid_channel(const std::string& v) {
    return v == "ask" || v == "vcpkg" || v == "system";
}

// The parsed resolution rules: a global default ("" = absent) + a per-dep
// map. An absent section is an empty ruleset (the system-first default).
struct rules {
    std::string def;                         // global default ("" = absent)
    std::map<std::string, std::string> deps; // per-dep policy
};

// The loader's result. `ok` is false when the section is malformed; on
// failure `r` is EMPTY (no partial truth) and `errors` carries the
// diagnostics. json::error line/col are 0 when the diagnostic is not
// parse-derived (the section's own shape errors keep their real positions).
struct result {
    bool ok = false;
    rules r;
    std::vector<json::error> errors; // empty iff ok
};

// THE TOTAL LOADER. Reads `rc_path`, extracts + validates the reserved
// "resolution" section. A missing or empty file is the honest degrade (ok,
// empty ruleset); a malformed section is a named diagnostic (never throws).
inline result load(const std::string& rc_path) {
    result r;
    std::error_code ec;
    if (!fs::exists(rc_path, ec) || ec) {
        r.ok = true; // no answer book yet: the system-first default
        return r;
    }
    std::ifstream in(rc_path, std::ios::binary);
    if (!in) {
        r.errors.push_back(
                json::error{1, 1, rc_path + ": cannot read"});
        return r;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
        r.ok = true; // a touched-but-unfilled book is not a parse failure
        return r;
    }
    auto pr = json::parse(text, rc_path);
    if (!pr.ok) {
        for (const auto& e : pr.errors)
            r.errors.push_back(
                    json::error{e.line, e.col, rc_path + ": " + e.message});
        return r;
    }
    if (!pr.value.is_object()) {
        r.errors.push_back(json::error{
                1, 1, rc_path + ": expected a JSON object"});
        return r;
    }
    // THE RESERVED SECTION. Absent: the honest system-first default.
    if (!pr.value.contains("resolution")) {
        r.ok = true;
        return r;
    }
    const auto& res = pr.value["resolution"];
    if (!res.is_object()) {
        r.errors.push_back(json::error{
                0, 0,
                rc_path + ": \"resolution\" must be an object "
                "{\"default\": \"ask|vcpkg|system\", \"deps\": {...}}"});
        return r;
    }
    for (auto& [k, v] : res.items()) {
        if (k == "default") {
            if (!v.is_string()) {
                r.errors.push_back(json::error{
                        0, 0,
                        rc_path + ": \"resolution.default\" must be a string"});
                return r;
            }
            const std::string val = v.get<std::string>();
            if (!is_valid_channel(val)) {
                r.errors.push_back(json::error{
                        0, 0,
                        rc_path + ": \"resolution.default\": unknown policy \"" +
                        val + "\" (the closed set: ask, vcpkg, system)"});
                return r;
            }
            r.r.def = val;
        } else if (k == "deps") {
            if (!v.is_object()) {
                r.errors.push_back(json::error{
                        0, 0,
                        rc_path + ": \"resolution.deps\" must be an object "
                        "{\"<dep>\": \"ask|vcpkg|system\"}"});
                return r;
            }
            for (auto& [dep, dv] : v.items()) {
                if (!dv.is_string()) {
                    r.errors.push_back(json::error{
                            0, 0,
                            rc_path + ": \"resolution.deps." + dep +
                            "\": expected a string value"});
                    return r;
                }
                const std::string val = dv.get<std::string>();
                if (!is_valid_channel(val)) {
                    r.errors.push_back(json::error{
                            0, 0,
                            rc_path + ": \"resolution.deps." + dep +
                            "\": unknown policy \"" + val +
                            "\" (the closed set: ask, vcpkg, system)"});
                    return r;
                }
                r.r.deps[dep] = val;
            }
        } else {
            r.errors.push_back(json::error{
                    0, 0,
                    rc_path + ": \"resolution\" has unknown member \"" + k +
                    "\" (the closed set: default, deps)"});
            return r;
        }
    }
    r.ok = true;
    return r;
}

// THE PRECEDENCE: the per-dep entry wins over the global default; an absent
// entry falls to the default ("" when neither is declared — the system-first
// default's signal).
inline std::string effective(const rules& r, const std::string& dep) {
    auto it = r.deps.find(dep);
    if (it != r.deps.end()) return it->second;
    return r.def;
}

// THE CHANNEL DECISION — one pure function, every consumer (install, doctor).
// `host_resolves` is the probe fact (injected — the caller probes the host,
// never the decision). `use_vcpkg` is the --use-vcpkg flag. `stdin_is_tty` +
// `ci` gate the ask (the V24 interactive gate). `prompt` is the injected
// accessor (empty = no prompt step: the fallback stands). Returns the decided
// channel ("system" | "vcpkg"), or "" with `err` set when the policy is
// explicit against reality (the host cannot serve a "system" demand).
inline std::string decide(
        const rules& r, const std::string& dep, bool host_resolves,
        bool use_vcpkg, bool stdin_is_tty, bool ci,
        const std::function<std::string(const std::string&)>& prompt,
        std::string& err) {
    err.clear();
    // THE CI/DOCKER ESCAPE HATCH: --use-vcpkg outranks EVERY policy and
    // prompts nothing.
    if (use_vcpkg) return "vcpkg";
    const std::string eff = effective(r, dep);
    if (eff == "vcpkg") return "vcpkg";
    if (eff == "system") {
        if (host_resolves) return "system";
        err = "dep \"" + dep +
              "\": resolution policy \"system\", but the host pkg-config "
              "cannot resolve it";
        return "";
    }
    if (eff.empty()) {
        // Absent: the V2.2 system-first default. No ask.
        return host_resolves ? "system" : "vcpkg";
    }
    // eff == "ask": THE ASK FLOWS — a TTY privilege, gated like the config
    // prompt (stdin is a TTY, CI unset, an accessor supplied).
    if (stdin_is_tty && !ci && prompt) {
        const std::string ans = prompt(dep);
        if (ans == "s" || ans == "system") {
            if (host_resolves) return "system";
            err = "dep \"" + dep +
                  "\": answered \"system\", but the host pkg-config cannot "
                  "resolve it";
            return "";
        }
        if (ans == "v" || ans == "vcpkg") return "vcpkg";
        // decline / EOF / invalid -> fall through to the config fallback
    }
    // THE FALLBACK (non-TTY, CI, declined, or no accessor): honor an explicit
    // global default, else the system-first default. NEVER blocks.
    if (r.def == "vcpkg") return "vcpkg";
    if (r.def == "system") {
        if (host_resolves) return "system";
        err = "dep \"" + dep +
              "\": resolution policy \"system\", but the host pkg-config "
              "cannot resolve it";
        return "";
    }
    // r.def == "ask" or absent -> the system-first default
    return host_resolves ? "system" : "vcpkg";
}

} // namespace vcpm::channel_policy