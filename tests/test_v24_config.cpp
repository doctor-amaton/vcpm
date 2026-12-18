// tests/test_v24_config.cpp — V24-R1: the closed "config" schema.
//
// The "config" block declares machine-local settings (SDK paths, env vars —
// VULKAN_SDK, VITASDK, console SDKs) that cannot be committed to vcpm.json
// and shouldn't pollute a generic .env file. R1 is the FOUNDATION: the closed
// schema PARSES and VALIDATES. R2 is the LOADER: env > .vcpmrc > default
// (~ expands on path types) > fail-fast. R3 is the PROMPT: a required key
// that resolves nowhere prompts, validates path existence BEFORE saving,
// persists to a deterministic flat JSON .vcpmrc (merge, never clobber), and
// gitignores it append-once. R4 is the GATE: the prompt is a TTY privilege —
// non-TTY / CI set / --non-interactive -> never blocks, fail-fast instead.
// The V15/V14/V8 integration is a later rung — the ladder works.
//
// The laws pinned here:
//   1. CLOSED TOP-LEVEL — "config" joins the closed top-level schema. Before
//      R1 it died as an unknown field; that death IS this rung's RED.
//   2. CLOSED MEMBERS — each entry maps a key to {env, prompt, type,
//      required?, default?}. An unknown member dies at parse, naming itself.
//   3. CLOSED TYPE ENUM — type is exactly path | string | bool. Anything else
//      dies at parse; the diagnostic TEACHES the enum (the V1 enum-law's own
//      posture: the message lists the legal values).
//   4. REQUIRED MEMBERS — env, prompt, type are required; required/default are
//      optional. A missing required member dies at parse, naming itself.
//   5. TOTALITY — parsing never throws; diagnostics carry file:line:col.
//   6. PRECEDENCE (R2) — env ALWAYS wins (never overridden by .vcpmrc) ->
//      .vcpmrc -> declared default (~ expands on path types ONLY) -> the
//      fail-fast diagnostic names the key, its env var, and .vcpmrc.
//   7. HONEST DEGRADE (R2) — a missing .vcpmrc is not an error; an optional
//      key that resolves nowhere is simply ABSENT (not fatal, not empty);
//      HOME-less ~ stays literal; a malformed .vcpmrc is fatal and named.
//   8. PROMPT PERSISTENCE (R3) — a prompted answer is validated (path
//      existence BEFORE saving), persisted to .vcpmrc (merge, never
//      clobber), and .gitignore gains .vcpmrc append-once.
//   9. NO PARTIAL TRUTH (R3) — a failed run persists NOTHING; the prompt is
//      never asked when env or .vcpmrc already answers.
//  10. CI SAFETY (R4) — the prompt is a TTY privilege: non-TTY stdin, CI set
//      (ANY non-empty value — over-blocking is safe, under-blocking is the
//      crime), or --non-interactive -> the prompt NEVER fires; a required
//      miss fail-fasts naming key, env var, and .vcpmrc.
//
// In tests, magic numbers are evidence. Every literal below is a claim.

#include "vcpm/config.hpp"
#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// helpers (mirror test_v1_manifest's — the diagnostic IS the contract)
// ---------------------------------------------------------------------------

static bool message_contains(const std::vector<vcpm::json::error>& errs,
                             const std::string& needle) {
    for (const auto& e : errs)
        if (e.message.find(needle) != std::string::npos) return true;
    return false;
}

// ---------------------------------------------------------------------------
// fixtures (exact line layout is load-bearing: line-pinned claims below)
// ---------------------------------------------------------------------------

// A valid config block: a required path key and an optional one carrying a
// default. env + prompt + type are the required members; required/default ride
// optionally. This is the Commander's own example shape.
static const char* k_config_valid = R"JSON({
  "name": "fixture",
  "config": {
    "vulkanSdk": {
      "env": "VULKAN_SDK",
      "prompt": "Path to Vulkan SDK",
      "type": "path",
      "required": true
    },
    "vitaSdk": {
      "env": "VITASDK",
      "prompt": "Path to VitaSDK installation",
      "type": "path",
      "default": "~/.local/share/vitasdk"
    }
  }
})JSON";

// An invalid type: "file" is not in the closed enum path|string|bool. The
// diagnostic must teach the enum, not just reject.
static const char* k_config_bad_type = R"JSON({
  "name": "fixture",
  "config": {
    "vulkanSdk": {
      "env": "VULKAN_SDK",
      "prompt": "Path to Vulkan SDK",
      "type": "file"
    }
  }
})JSON";

// An unknown member: "verbose" is not in the closed member set. It dies at
// parse, naming itself — the closed-schema law at the config rung.
static const char* k_config_unknown_member = R"JSON({
  "name": "fixture",
  "config": {
    "vulkanSdk": {
      "env": "VULKAN_SDK",
      "prompt": "Path to Vulkan SDK",
      "type": "path",
      "verbose": true
    }
  }
})JSON";

// A missing required member: env is required; this entry lacks it. The
// diagnostic must name the missing member.
static const char* k_config_missing_env = R"JSON({
  "name": "fixture",
  "config": {
    "vulkanSdk": {
      "prompt": "Path to Vulkan SDK",
      "type": "path"
    }
  }
})JSON";

// A config entry that is not an object: the value must be a {..} map, not a
// bare string. The shape law applies inside the block too.
static const char* k_config_entry_not_object = R"JSON({
  "name": "fixture",
  "config": {
    "vulkanSdk": "VULKAN_SDK"
  }
})JSON";

// ---------------------------------------------------------------------------
// 1. the valid config block validates (R1's RED: "config" died as an
//    unknown top-level field — that death IS the rung's RED)
// ---------------------------------------------------------------------------

static void test_config_accepts_valid_block() {
    auto vr = vcpm::manifest::validate(k_config_valid, "vcpm.json");
    CHECK_MSG(vr.ok, "a valid config block must validate");
    CHECK_MSG(vr.errors.empty(), "no errors on a valid config block");
}

// ---------------------------------------------------------------------------
// 2. an invalid type dies, teaching the closed enum
// ---------------------------------------------------------------------------

static void test_config_rejects_invalid_type() {
    auto vr = vcpm::manifest::validate(k_config_bad_type, "vcpm.json");
    CHECK(!vr.ok);
    CHECK_MSG(message_contains(vr.errors, "path"), "enum diagnostic lists path");
    CHECK_MSG(message_contains(vr.errors, "string"),
              "enum diagnostic lists string");
    CHECK_MSG(message_contains(vr.errors, "bool"), "enum diagnostic lists bool");
}

// ---------------------------------------------------------------------------
// 3. an unknown member dies, naming itself
// ---------------------------------------------------------------------------

static void test_config_rejects_unknown_member() {
    auto vr = vcpm::manifest::validate(k_config_unknown_member, "vcpm.json");
    CHECK(!vr.ok);
    CHECK_MSG(message_contains(vr.errors, "verbose"),
              "unknown config member must be named in the diagnostic");
}

// ---------------------------------------------------------------------------
// 4. a missing required member dies, naming the member
// ---------------------------------------------------------------------------

static void test_config_rejects_missing_required() {
    auto vr = vcpm::manifest::validate(k_config_missing_env, "vcpm.json");
    CHECK(!vr.ok);
    CHECK_MSG(message_contains(vr.errors, "env"),
              "missing required member must be named in the diagnostic");
}

// ---------------------------------------------------------------------------
// 5. a non-object config entry dies (the shape law reaches inside the block)
// ---------------------------------------------------------------------------

static void test_config_rejects_entry_not_object() {
    auto vr = vcpm::manifest::validate(k_config_entry_not_object, "vcpm.json");
    CHECK(!vr.ok);
}

// ---------------------------------------------------------------------------
// V24-R2: the resolution loader — env > .vcpmrc > default > fail-fast
// ---------------------------------------------------------------------------
//
// The loader is ONE shared function (the Commander's stone tablet): the
// environment variable ALWAYS wins, .vcpmrc is the machine-local answer
// book, `default` is the declared fallback (~ expands on path types only),
// and a required key that resolves nowhere dies with a diagnostic naming
// the key, its env var, and .vcpmrc. The env accessor is INJECTED — tests
// fake the environment; the resolver never calls getenv behind anyone's
// back (provenance over folklore).

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-v24-XXXXXX";
    std::vector<char> buf(sizeof(tmpl));
    std::memcpy(buf.data(), tmpl, sizeof(tmpl));
    const char* d = mkdtemp(buf.data());
    return d ? std::string(d) : std::string();
}

static void write_file(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    out << content;
}

static std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The parsed config map — R1's model member, reached the way test_v23_evidence
// reaches sdks: once the member exists, the model IS the test's evidence.
static std::map<std::string, vcpm::manifest::config_entry> config_of(
        const char* text) {
    auto vr = vcpm::manifest::validate(text, "vcpm.json");
    CHECK_MSG(vr.ok, "fixture must validate");
    return vr.manifest.config;
}

static vcpm::config::env_fn fake_env(
        const std::map<std::string, std::string>& vars) {
    return [&vars](const std::string& name) -> std::string {
        auto it = vars.find(name);
        return it == vars.end() ? std::string() : it->second;
    };
}

static const vcpm::config::resolved* find(
        const std::vector<vcpm::config::resolved>& values,
        const std::string& key) {
    for (const auto& v : values)
        if (v.key == key) return &v;
    return nullptr;
}

// vitaSdk alone: optional (required omitted), path type, tilde default.
static const char* k_config_default_only = R"JSON({
  "name": "fixture",
  "config": {
    "vitaSdk": {
      "env": "VITASDK",
      "prompt": "Path to VitaSDK installation",
      "type": "path",
      "default": "~/.local/share/vitasdk"
    }
  }
})JSON";

// A string-type default carrying a tilde — ~ must stay LITERAL (expansion
// is a path-type privilege).
static const char* k_config_string_default = R"JSON({
  "name": "fixture",
  "config": {
    "tool": {
      "env": "MY_TOOL",
      "prompt": "Tool name",
      "type": "string",
      "default": "~/not-expanded"
    }
  }
})JSON";

// One optional entry with no default: it resolves nowhere and must be
// ABSENT from the resolved set — not fatal, not empty-valued.
static const char* k_config_optional_only = R"JSON({
  "name": "fixture",
  "config": {
    "extra": {
      "env": "MY_EXTRA",
      "prompt": "Extra setting",
      "type": "string"
    }
  }
})JSON";

// 6. env ALWAYS wins — .vcpmrc never overrides the environment, never clobbers
static void test_resolve_env_wins_over_rc() {
    std::string tmp = make_tmpdir();
    CHECK_MSG(!tmp.empty(), "tmpdir created");
    std::string rc = tmp + "/.vcpmrc";
    const std::string rc_body =
        R"JSON({"vulkanSdk": "/from/rc", "vitaSdk": "/rc/vita"})JSON";
    write_file(rc, rc_body);

    std::map<std::string, std::string> env;
    env["VULKAN_SDK"] = "/from/env";
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env));

    CHECK_MSG(r.ok, "env+rc resolution succeeds");
    const auto* vulkan = find(r.values, "vulkanSdk");
    CHECK_MSG(vulkan != nullptr, "vulkanSdk resolved");
    if (vulkan) {
        CHECK_MSG(vulkan->value == "/from/env", "env ALWAYS wins over .vcpmrc");
        CHECK_MSG(vulkan->source == "env", "provenance names env");
    }
    const auto* vita = find(r.values, "vitaSdk");
    CHECK_MSG(vita != nullptr, "vitaSdk resolved");
    if (vita) {
        CHECK_MSG(vita->value == "/rc/vita", ".vcpmrc feeds the fallback");
        CHECK_MSG(vita->source == "vcpmrc", "provenance names vcpmrc");
    }
    CHECK_MSG(read_file(rc) == rc_body, "the loader never modifies .vcpmrc");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 7. the declared default resolves, and ~ expands on PATH types only
static void test_resolve_default_tilde_expands_on_path() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env;
    env["HOME"] = "/home/doctor";
    auto r = vcpm::config::resolve(config_of(k_config_default_only),
                                   tmp + "/.vcpmrc", fake_env(env));
    CHECK_MSG(r.ok, "default resolution succeeds");
    const auto* vita = find(r.values, "vitaSdk");
    CHECK_MSG(vita != nullptr, "vitaSdk resolved");
    if (vita) {
        CHECK_MSG(vita->value == "/home/doctor/.local/share/vitasdk",
                  "~ expands to HOME on path types");
        CHECK_MSG(vita->source == "default", "provenance names default");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 8. on a STRING type the tilde stays literal — expansion is path-only
static void test_resolve_tilde_literal_on_string_type() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env;
    env["HOME"] = "/home/doctor";
    auto r = vcpm::config::resolve(config_of(k_config_string_default),
                                   tmp + "/.vcpmrc", fake_env(env));
    CHECK_MSG(r.ok, "string default resolves");
    const auto* tool = find(r.values, "tool");
    CHECK_MSG(tool != nullptr, "tool resolved");
    if (tool) {
        CHECK_MSG(tool->value == "~/not-expanded",
                  "~ stays literal on non-path types");
        CHECK_MSG(tool->source == "default", "provenance names default");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 9. HOME unset: ~ cannot expand — the value stays LITERAL (honest degrade,
//    never a fabricated home)
static void test_resolve_tilde_without_home_stays_literal() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env; // no HOME
    auto r = vcpm::config::resolve(config_of(k_config_default_only),
                                   tmp + "/.vcpmrc", fake_env(env));
    CHECK_MSG(r.ok, "HOME-less default still resolves");
    const auto* vita = find(r.values, "vitaSdk");
    CHECK_MSG(vita != nullptr, "vitaSdk resolved");
    if (vita) {
        CHECK_MSG(vita->value == "~/.local/share/vitasdk",
                  "~ without HOME stays literal");
        CHECK_MSG(vita->source == "default", "provenance names default");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 10. a required key that resolves nowhere fails fast, naming key + env + rc
static void test_resolve_required_unresolved_fails_fast() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env; // nothing set
    auto r = vcpm::config::resolve(config_of(k_config_valid),
                                   tmp + "/.vcpmrc", fake_env(env));
    CHECK_MSG(!r.ok, "a required key unresolved must fail");
    CHECK_MSG(r.values.empty(), "failure carries no partial values");
    CHECK_MSG(!r.errors.empty(), "a diagnostic is issued");
    if (!r.errors.empty()) {
        const std::string& m = r.errors[0].message;
        CHECK_MSG(m.find("vulkanSdk") != std::string::npos,
                  "the diagnostic names the config key");
        CHECK_MSG(m.find("VULKAN_SDK") != std::string::npos,
                  "the diagnostic names the env var");
        CHECK_MSG(m.find(".vcpmrc") != std::string::npos,
                  "the diagnostic names .vcpmrc");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 11. an optional key that resolves nowhere is ABSENT — not fatal, not empty
static void test_resolve_optional_unresolved_absent() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env;
    auto r = vcpm::config::resolve(config_of(k_config_optional_only),
                                   tmp + "/.vcpmrc", fake_env(env));
    CHECK_MSG(r.ok, "an optional key resolving nowhere is not fatal");
    CHECK_MSG(r.errors.empty(), "no diagnostic for an optional absence");
    CHECK_MSG(find(r.values, "extra") == nullptr,
              "the unresolved optional key is ABSENT, not empty-valued");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 12. a malformed .vcpmrc is fatal and named — the machine-local answer book
//     cannot be trusted when it does not parse
static void test_resolve_malformed_rc_is_fatal() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    write_file(rc, "{not json");
    std::map<std::string, std::string> env;
    env["VULKAN_SDK"] = "/from/env"; // env cannot save a broken rc
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env));
    CHECK_MSG(!r.ok, "a malformed .vcpmrc is fatal");
    CHECK_MSG(!r.errors.empty(), "the diagnostic is issued");
    if (!r.errors.empty()) {
        CHECK_MSG(r.errors[0].message.find(rc) != std::string::npos,
                  "the diagnostic names the .vcpmrc path");
        CHECK_MSG(r.errors[0].line >= 1, "the parse error carries a position");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 13. a non-string .vcpmrc value is fatal — rc values are strings on the wire
static void test_resolve_non_string_rc_value_is_fatal() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    write_file(rc, R"JSON({"vitaSdk": 42})JSON");
    std::map<std::string, std::string> env;
    env["VULKAN_SDK"] = "/from/env";
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env));
    CHECK_MSG(!r.ok, "a non-string .vcpmrc value is fatal");
    CHECK_MSG(!r.errors.empty(), "the diagnostic is issued");
    if (!r.errors.empty()) {
        CHECK_MSG(r.errors[0].message.find("vitaSdk") != std::string::npos,
                  "the diagnostic names the offending key");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 14. stale .vcpmrc keys (entries removed from vcpm.json) are ignored —
//     machine-local leftovers must not kill the build
static void test_resolve_stale_rc_keys_ignored() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    write_file(rc, R"JSON({"vulkanSdk": "/rc/v", "vitaSdk": "/rc/vita", "ghostKey": "/stale"})JSON");
    std::map<std::string, std::string> env;
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env));
    CHECK_MSG(r.ok, "a stale .vcpmrc key is not an error");
    CHECK_MSG(r.values.size() == 2, "only declared keys resolve");
    CHECK_MSG(find(r.values, "ghostKey") == nullptr,
              "undeclared .vcpmrc keys are ignored");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 15. a missing .vcpmrc is an honest degrade — no rc, no error, env still wins
static void test_resolve_missing_rc_is_honest_degrade() {
    std::string tmp = make_tmpdir(); // no .vcpmrc written
    std::map<std::string, std::string> env;
    env["VULKAN_SDK"] = "/from/env";
    env["VITASDK"] = "/from/env";
    auto r = vcpm::config::resolve(config_of(k_config_valid),
                                   tmp + "/.vcpmrc", fake_env(env));
    CHECK_MSG(r.ok, "a missing .vcpmrc is an honest degrade, not an error");
    CHECK_MSG(r.errors.empty(), "no diagnostic for a missing .vcpmrc");
    CHECK_MSG(r.values.size() == 2, "both keys resolve from env");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 16. an EMPTY .vcpmrc file degrades to "no answers" — a touched-but-unfilled
//     file is not a parse failure
static void test_resolve_empty_rc_is_honest_degrade() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    write_file(rc, "");
    std::map<std::string, std::string> env;
    env["VULKAN_SDK"] = "/from/env";
    env["VITASDK"] = "/from/env";
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env));
    CHECK_MSG(r.ok, "an empty .vcpmrc is not an error");
    CHECK_MSG(r.errors.empty(), "no diagnostic for an empty .vcpmrc");
    CHECK_MSG(r.values.size() == 2, "both keys resolve from env");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// ---------------------------------------------------------------------------
// V24-R3: the interactive prompt + .gitignore hygiene
// ---------------------------------------------------------------------------
//
// The loader's terminal step grows a prompt injection — the SAME injected-
// accessor pattern as env (no sneakiness on stdin either). A required key
// that resolves nowhere prompts (the entry's own prompt text rides the
// entry); the answer is validated (path existence BEFORE saving), persisted
// to a deterministic flat JSON .vcpmrc (merge, never clobber), and .vcpmrc
// is appended to .gitignore append-once. No prompt function -> the R2
// fail-fast stands (the 3-arg resolve delegates to the 4-arg with none).

// Two REQUIRED string keys: one answers, one declines — the partial-truth
// probe. (required: true on both — an optional key resolves nowhere silently,
// it never prompts.)
static const char* k_config_two_required = R"JSON({
  "name": "fixture",
  "config": {
    "first": {
      "env": "FIRST_KEY",
      "prompt": "First",
      "type": "string",
      "required": true
    },
    "second": {
      "env": "SECOND_KEY",
      "prompt": "Second",
      "type": "string",
      "required": true
    }
  }
})JSON";

// A required STRING key with no default: the pure prompt case — no path
// validation (that is a path-type privilege), no default shortcut.
static const char* k_config_prompt_string = R"JSON({
  "name": "fixture",
  "config": {
    "tool": {
      "env": "MY_TOOL",
      "prompt": "Tool name",
      "type": "string",
      "required": true
    }
  }
})JSON";

// 17. a prompted answer resolves, persists to .vcpmrc, and gitignores it
static void test_resolve_prompt_resolves_persists_gitignores() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    int prompt_calls = 0;
    auto prompt = [&prompt_calls](
            const vcpm::manifest::config_entry& e) -> std::string {
        ++prompt_calls;
        CHECK_MSG(e.prompt == "Tool name",
                  "the entry's prompt text rides the call");
        return "/typed/value";
    };
    auto r = vcpm::config::resolve(config_of(k_config_prompt_string), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(r.ok, "prompted resolution succeeds");
    CHECK_EQ(prompt_calls, 1);
    const auto* tool = find(r.values, "tool");
    CHECK_MSG(tool != nullptr, "tool resolved");
    if (tool) {
        CHECK_MSG(tool->value == "/typed/value", "the entered value rides");
        CHECK_MSG(tool->source == "prompt", "provenance names prompt");
    }
    CHECK_MSG(read_file(rc).find("\"tool\"") != std::string::npos,
              "the answer persisted to .vcpmrc");
    CHECK_MSG(read_file(tmp + "/.gitignore") == ".vcpmrc\n",
              ".gitignore created with .vcpmrc");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 18. a prompted PATH is validated before saving — a lie never persists
static void test_resolve_prompt_path_must_exist() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    auto prompt = [](const vcpm::manifest::config_entry&) -> std::string {
        return "/nonexistent/sdk/path";
    };
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(!r.ok, "a prompted path that does not exist fails");
    CHECK_MSG(!r.errors.empty(), "a diagnostic is issued");
    if (!r.errors.empty()) {
        CHECK_MSG(r.errors[0].message.find("vulkanSdk") != std::string::npos,
                  "the diagnostic names the config key");
        CHECK_MSG(r.errors[0].message.find("/nonexistent/sdk/path") !=
                          std::string::npos,
                  "the diagnostic names the offending path");
    }
    CHECK_MSG(!std::filesystem::exists(rc),
              "the lie never persisted to .vcpmrc");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 19. a prompted path that EXISTS resolves and persists
static void test_resolve_prompt_path_existing_resolves() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    auto prompt = [&tmp](const vcpm::manifest::config_entry&) -> std::string {
        return tmp; // the tmpdir itself exists
    };
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(r.ok, "an existing prompted path resolves");
    const auto* vulkan = find(r.values, "vulkanSdk");
    CHECK_MSG(vulkan != nullptr && vulkan->source == "prompt",
              "provenance names prompt");
    CHECK_MSG(read_file(rc).find(tmp) != std::string::npos,
              "the answer persisted");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 20. a declined prompt (EOF/cancel) fails fast, naming the key
static void test_resolve_prompt_declined_fails_fast() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    auto prompt = [](const vcpm::manifest::config_entry&) -> std::string {
        return ""; // declined
    };
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(!r.ok, "a declined required prompt fails");
    CHECK_MSG(!r.errors.empty(), "a diagnostic is issued");
    if (!r.errors.empty())
        CHECK_MSG(r.errors[0].message.find("vulkanSdk") != std::string::npos,
                  "the diagnostic names the config key");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 21. the rc write MERGES — existing answers are never clobbered
static void test_resolve_prompt_merges_never_clobbers() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    write_file(rc, R"JSON({"vitaSdk": "/kept/vita"})JSON");
    std::map<std::string, std::string> env;
    auto prompt = [](const vcpm::manifest::config_entry&) -> std::string {
        return "/typed/value";
    };
    auto r = vcpm::config::resolve(config_of(k_config_prompt_string), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(r.ok, "merge resolution succeeds");
    auto back = vcpm::json::parse(read_file(rc), rc);
    CHECK_MSG(back.ok, "the written .vcpmrc parses");
    if (back.ok) {
        CHECK_MSG(back.value.contains("vitaSdk") &&
                          back.value["vitaSdk"] == "/kept/vita",
                  "the existing answer survived");
        CHECK_MSG(back.value.contains("tool") &&
                          back.value["tool"] == "/typed/value",
                  "the prompted answer joined");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 22. the prompt is NEVER asked when env or .vcpmrc already answers
static void test_resolve_prompt_not_asked_when_answered() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    env["VULKAN_SDK"] = "/from/env";
    env["VITASDK"] = "/from/env";
    bool asked = false;
    auto prompt = [&asked](const vcpm::manifest::config_entry&) -> std::string {
        asked = true;
        return "/should/not/happen";
    };
    auto r = vcpm::config::resolve(config_of(k_config_valid), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(r.ok, "resolution succeeds without prompting");
    CHECK_MSG(!asked, "the prompt is never asked when answered");
    const auto* vulkan = find(r.values, "vulkanSdk");
    CHECK_MSG(vulkan != nullptr && vulkan->source == "env", "env still wins");
    CHECK_MSG(!std::filesystem::exists(rc),
              "no .vcpmrc written when nothing was prompted");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 23. no partial truth: a failed run persists NOTHING (the answer is lost,
//     re-prompted next run — the user fixes the failure and re-runs)
static void test_resolve_prompt_no_partial_persistence() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    auto prompt = [](const vcpm::manifest::config_entry& e) -> std::string {
        return e.env == "FIRST_KEY" ? "/typed/first" : std::string();
    };
    auto r = vcpm::config::resolve(config_of(k_config_two_required), rc,
                                   fake_env(env), prompt);
    CHECK_MSG(!r.ok, "a declined required key fails the run");
    CHECK_MSG(!std::filesystem::exists(rc),
              "a failed run persists NOTHING (no partial truth)");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 24. .gitignore hygiene — append-once, never duplicating, never clobbering
static void test_gitignore_append_once_law() {
    std::string tmp = make_tmpdir();
    std::string gi = tmp + "/.gitignore";

    // absent -> created with the entry
    CHECK_MSG(vcpm::config::ensure_gitignored(gi, ".vcpmrc"),
              "the file was created");
    CHECK_MSG(read_file(gi) == ".vcpmrc\n", "created with exactly the entry");

    // present -> untouched (never duplicating)
    CHECK_MSG(!vcpm::config::ensure_gitignored(gi, ".vcpmrc"),
              "the present entry is left alone");
    CHECK_MSG(read_file(gi) == ".vcpmrc\n", "no duplicate was appended");

    // other content -> appended, existing content intact
    write_file(gi, "*.o\nbuild/\n");
    CHECK_MSG(vcpm::config::ensure_gitignored(gi, ".vcpmrc"),
              "the entry was appended");
    CHECK_MSG(read_file(gi) == "*.o\nbuild/\n.vcpmrc\n",
              "existing content intact, entry appended");

    // no trailing newline -> appended cleanly
    write_file(gi, "*.o");
    CHECK_MSG(vcpm::config::ensure_gitignored(gi, ".vcpmrc"),
              "the entry was appended");
    CHECK_MSG(read_file(gi) == "*.o\n.vcpmrc\n",
              "a newline was added before the entry");

    // a COMMENTED entry does not count (it ignores nothing)
    write_file(gi, "# .vcpmrc\n");
    CHECK_MSG(vcpm::config::ensure_gitignored(gi, ".vcpmrc"),
              "a commented entry is not an entry");
    CHECK_MSG(read_file(gi) == "# .vcpmrc\n.vcpmrc\n",
              "the real entry was appended");

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 25. round trip: the persisted .vcpmrc answers the NEXT run — the prompt
//     is a one-time ask
static void test_resolve_prompt_round_trip() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    auto prompt = [](const vcpm::manifest::config_entry&) -> std::string {
        return "/typed/value";
    };
    auto r1 = vcpm::config::resolve(config_of(k_config_prompt_string), rc,
                                    fake_env(env), prompt);
    CHECK_MSG(r1.ok, "first run prompts and persists");

    // second run: the rc answers — the prompt is never asked
    bool asked = false;
    auto prompt2 = [&asked](const vcpm::manifest::config_entry&) -> std::string {
        asked = true;
        return "";
    };
    auto r2 = vcpm::config::resolve(config_of(k_config_prompt_string), rc,
                                    fake_env(env), prompt2);
    CHECK_MSG(r2.ok, "second run resolves from .vcpmrc");
    CHECK_MSG(!asked, "the prompt is a one-time ask");
    const auto* tool = find(r2.values, "tool");
    CHECK_MSG(tool != nullptr && tool->source == "vcpmrc",
              "provenance now names vcpmrc");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// ---------------------------------------------------------------------------
// V24-R4: CI safety — the prompt is a TTY privilege
// ---------------------------------------------------------------------------
//
// When stdin is not a TTY, CI is set (ANY non-empty value — CI=1, CI=true,
// even CI=0: the safety direction is over-blocking, never under), or the
// caller passed --non-interactive, the loader NEVER blocks on input: a
// required key missing from env/.vcpmrc/default fail-fasts with the R2
// diagnostic (naming key, env var, .vcpmrc). The gate lives in the loader
// (resolve_interactive) — pure, injected, testable; the R5 CLI wires
// isatty(fileno(stdin)) + the flag + the real stdin prompt.

// 26. TTY + no CI + no flag -> the prompt fires (the gate never over-blocks)
static void test_resolve_interactive_tty_prompts() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    int prompt_calls = 0;
    auto prompt = [&prompt_calls](
            const vcpm::manifest::config_entry&) -> std::string {
        ++prompt_calls;
        return "/typed/value";
    };
    auto r = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                               rc, fake_env(env), prompt,
                                               true, false);
    CHECK_MSG(r.ok, "TTY + no CI: the prompt fires");
    CHECK_EQ(prompt_calls, 1);
    const auto* tool = find(r.values, "tool");
    CHECK_MSG(tool != nullptr && tool->source == "prompt",
              "provenance names prompt");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 27. non-TTY -> never blocks: fail-fast, the prompt NEVER fires
static void test_resolve_interactive_non_tty_never_blocks() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    std::map<std::string, std::string> env;
    bool asked = false;
    auto prompt = [&asked](const vcpm::manifest::config_entry&) -> std::string {
        asked = true;
        return "/should/not/happen";
    };
    auto r = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                               rc, fake_env(env), prompt,
                                               false, false);
    CHECK_MSG(!r.ok, "non-TTY: a required miss fails fast");
    CHECK_MSG(!asked, "the prompt NEVER fires on a non-TTY");
    CHECK_MSG(!r.errors.empty(), "a diagnostic is issued");
    if (!r.errors.empty()) {
        const std::string& m = r.errors[0].message;
        CHECK_MSG(m.find("tool") != std::string::npos, "names the config key");
        CHECK_MSG(m.find("MY_TOOL") != std::string::npos, "names the env var");
        CHECK_MSG(m.find(".vcpmrc") != std::string::npos, "names .vcpmrc");
    }
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 28. CI=1 -> never blocks, even on a TTY
static void test_resolve_interactive_ci_blocks() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env;
    env["CI"] = "1";
    bool asked = false;
    auto prompt = [&asked](const vcpm::manifest::config_entry&) -> std::string {
        asked = true;
        return "/should/not/happen";
    };
    auto r = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                               tmp + "/.vcpmrc", fake_env(env),
                                               prompt, true, false);
    CHECK_MSG(!r.ok, "CI=1: never blocks, even on a TTY");
    CHECK_MSG(!asked, "the prompt NEVER fires in CI");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 29. --non-interactive -> never blocks, even on a TTY without CI
static void test_resolve_interactive_flag_blocks() {
    std::string tmp = make_tmpdir();
    std::map<std::string, std::string> env;
    bool asked = false;
    auto prompt = [&asked](const vcpm::manifest::config_entry&) -> std::string {
        asked = true;
        return "/should/not/happen";
    };
    auto r = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                               tmp + "/.vcpmrc", fake_env(env),
                                               prompt, true, true);
    CHECK_MSG(!r.ok, "--non-interactive: never blocks");
    CHECK_MSG(!asked, "the prompt NEVER fires with the flag");
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// 30. the CI value law: empty = unset (the env law — prompts); ANY non-empty
//     blocks (CI=true, even CI=0 — over-blocking is the safe direction,
//     under-blocking is the crime)
static void test_resolve_interactive_ci_value_law() {
    std::string tmp = make_tmpdir();
    std::string rc = tmp + "/.vcpmrc";
    bool asked = false;
    auto prompt = [&asked](const vcpm::manifest::config_entry&) -> std::string {
        asked = true;
        return "/typed/value";
    };

    // CI=true (the GitHub Actions convention) -> blocked
    std::map<std::string, std::string> env_true;
    env_true["CI"] = "true";
    asked = false;
    auto r1 = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                                rc, fake_env(env_true), prompt,
                                                true, false);
    CHECK_MSG(!r1.ok, "CI=true blocks");
    CHECK_MSG(!asked, "the prompt was not asked");

    // CI=0 -> ALSO blocked (safety-first: any non-empty value)
    std::map<std::string, std::string> env_zero;
    env_zero["CI"] = "0";
    asked = false;
    auto r2 = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                                rc, fake_env(env_zero), prompt,
                                                true, false);
    CHECK_MSG(!r2.ok, "CI=0 also blocks (safety-first)");
    CHECK_MSG(!asked, "the prompt was not asked");

    // CI="" (empty = unset, the env law) -> the prompt fires
    std::map<std::string, std::string> env_empty;
    env_empty["CI"] = "";
    asked = false;
    auto r3 = vcpm::config::resolve_interactive(config_of(k_config_prompt_string),
                                                rc, fake_env(env_empty), prompt,
                                                true, false);
    CHECK_MSG(r3.ok, "CI=\"\" is unset: the prompt fires");
    CHECK_MSG(asked, "the prompt was asked");

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// ---------------------------------------------------------------------------

int main() {
    test_config_accepts_valid_block();
    test_config_rejects_invalid_type();
    test_config_rejects_unknown_member();
    test_config_rejects_missing_required();
    test_config_rejects_entry_not_object();
    test_resolve_env_wins_over_rc();
    test_resolve_default_tilde_expands_on_path();
    test_resolve_tilde_literal_on_string_type();
    test_resolve_tilde_without_home_stays_literal();
    test_resolve_required_unresolved_fails_fast();
    test_resolve_optional_unresolved_absent();
    test_resolve_malformed_rc_is_fatal();
    test_resolve_non_string_rc_value_is_fatal();
    test_resolve_stale_rc_keys_ignored();
    test_resolve_missing_rc_is_honest_degrade();
    test_resolve_empty_rc_is_honest_degrade();
    test_resolve_prompt_resolves_persists_gitignores();
    test_resolve_prompt_path_must_exist();
    test_resolve_prompt_path_existing_resolves();
    test_resolve_prompt_declined_fails_fast();
    test_resolve_prompt_merges_never_clobbers();
    test_resolve_prompt_not_asked_when_answered();
    test_resolve_prompt_no_partial_persistence();
    test_gitignore_append_once_law();
    test_resolve_prompt_round_trip();
    test_resolve_interactive_tty_prompts();
    test_resolve_interactive_non_tty_never_blocks();
    test_resolve_interactive_ci_blocks();
    test_resolve_interactive_flag_blocks();
    test_resolve_interactive_ci_value_law();
    return harness::summary("test_v24_config");
}