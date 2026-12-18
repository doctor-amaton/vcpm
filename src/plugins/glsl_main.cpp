// src/plugins/glsl_main.cpp — vcpm-plugin-glsl: the bundled GLSL→SPIR-V build
// plugin. First-party C++, vendored nlohmann, V8 wire protocol (api_version 1).
//
// Product knowledge about GLSL lives HERE and nowhere else — the vcpm schema
// stays product-free (the Commander's law). The contract is pinned by
// tests/test_v8_glsl_plugin.cpp.
//
// CONFIG (open per the V8 law; the plugin enforces its own shape):
//   src       required: array of non-empty strings, project-root relative;
//             glob-magic entries (* ? [...]) expand at generation time (the
//             shared vcpm glob law — vcpm/glob.hpp); a pattern matching
//             nothing dies naming the pattern (the zero-match law)
//   outDir    required: non-empty string, project-root relative
//   compiler  optional: string, default "glslangValidator"; unknown fields ignored
//
// STAGE INFERENCE (the filename law):
//   .vert/.frag/.comp extension            → that stage
//   <stem>.<stage>.glsl compound form      → the penultimate extension
//   bare .glsl with a _stage stem suffix   → diesel's naming law
//   anything else                            → die naming the file
//
// SEMANTICS IN, FLAGS OUT: context.optimize_level null → no flag, 0 → -Od,
// >=1 → -O. The manifest declares `optimize` once, top-level; the plugin
// translates it. Raw glslang flags never ride in vcpm.json.
//
// OUTPUTS: <outDir>/<stem>.<stage>.spv — one edge per shader, per-edge vars
// (compiler, optflags, stage). Duplicate src entries dedupe; two distinct
// sources claiming one output die naming the collision. Empty src = valid no-op.
//
// REQUIRED TOOLS: a bare-name compiler rides required_tools (vcpm probes it
// before ninja); an absolute-path compiler is trusted without probing.

#include <nlohmann/json.hpp>

#include "vcpm/glob.hpp" // THE glob law — one implementation, shared with the core

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

// The plugin's three stages. glslang knows more (tesc, geom, mesh, ray-*...);
// the plugin's law is vert|frag|comp — schema sprawl is the product killer.
const char* const k_stages[] = {"vert", "frag", "comp"};

int die(const std::string& msg) {
    std::fprintf(stderr, "vcpm-plugin-glsl: %s\n", msg.c_str());
    return 1;
}

// Total stdin read: EINTR-retried POSIX reads to EOF. A broken pipe surfaces
// later as a parse failure — the plugin never crashes, it diagnoses.
std::string read_all_stdin() {
    std::string s;
    char buf[65536];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            return s; // partial; the parse below dies honestly
        }
        if (n == 0) break;
        s.append(buf, static_cast<size_t>(n));
    }
    return s;
}

// The filename law: stage from (1) the final extension when it is a known
// stage, (2) the penultimate extension of a .glsl compound form, (3) the
// stem suffix _stage of a bare .glsl file (diesel's naming law). Empty when
// nothing applies — the caller dies naming the file.
std::string infer_stage(const std::string& src) {
    const std::string base = fs::path(src).filename().string();
    const size_t dot = base.rfind('.');
    if (dot == std::string::npos) return {};
    const std::string ext = base.substr(dot + 1);
    for (const char* s : k_stages)
        if (ext == s) return s;
    if (ext != "glsl") return {};
    // Compound form: <stem>.<stage>.glsl — glslang's own spelling.
    if (dot > 0) {
        const size_t dot2 = base.rfind('.', dot - 1);
        if (dot2 != std::string::npos) {
            const std::string mid = base.substr(dot2 + 1, dot - dot2 - 1);
            for (const char* s : k_stages)
                if (mid == s) return s;
        }
    }
    // Bare .glsl: the stem-suffix law (glass_vert.glsl → vert).
    const std::string stem = base.substr(0, dot);
    for (const char* s : k_stages) {
        const std::string suffix = std::string("_") + s;
        if (stem.size() >= suffix.size() &&
            stem.compare(stem.size() - suffix.size(), suffix.size(),
                        suffix) == 0)
            return s;
    }
    return {};
}

// The output path law: <outDir>/<stem>.<stage>.spv, stem = basename minus the
// final extension. d.vert.glsl's stem is "d.vert" → d.vert.vert.spv is the
// honest, deterministic answer (never hand-waved away).
std::string output_path(const std::string& out_dir, const std::string& src,
                        const std::string& stage) {
    const std::string base = fs::path(src).filename().string();
    const size_t dot = base.rfind('.');
    const std::string stem =
        (dot == std::string::npos) ? base : base.substr(0, dot);
    return out_dir + "/" + stem + "." + stage + ".spv";
}

} // namespace

int main() {
    // --- the payload: total read, total parse --------------------------------
    const std::string raw = read_all_stdin();
    json payload;
    try {
        payload = json::parse(raw);
    } catch (const std::exception& e) {
        return die(std::string("payload is not valid JSON: ") + e.what());
    }
    if (!payload.is_object())
        return die("payload must be a JSON object");
    if (!payload.contains("api_version") ||
        !payload["api_version"].is_number_integer() ||
        payload["api_version"].get<int>() != 1)
        return die("payload api_version must be the integer 1");
    if (!payload.contains("config") || !payload["config"].is_object())
        return die("payload field \"config\" must be an object");
    const json& config = payload["config"];

    // --- config laws: src (required), outDir (required), compiler (optional) ----
    std::vector<std::string> srcs;
    if (!config.contains("src"))
        return die("config field \"src\" is required "
                   "(array of non-empty strings)");
    if (!config["src"].is_array())
        return die("config field \"src\" must be an array of non-empty strings");
    for (const auto& entry : config["src"]) {
        if (!entry.is_string() || entry.get<std::string>().empty())
            return die("config field \"src\" entries must be non-empty strings");
        srcs.push_back(entry.get<std::string>());
    }

    // --- the glob law (V8-R4): magic src entries expand at generation time ----
    // Open-config law: the plugin owns its config semantics, so glob expansion
    // of src lives HERE — and the law is SHARED with the vcpm core
    // (vcpm/glob.hpp), so built-in and plugin targets can never diverge on
    // what a glob means. Magic chars per segment: * ? [...]; FNM_PATHNAME
    // keeps * from eating slashes; expansion is lexicographic (determinism is
    // a law). A magic pattern matching NOTHING dies naming the pattern — a
    // silently empty target is the stale-binary bug class (the V2 law,
    // extended to plugin src). Adding an asset therefore regenerates on the
    // next build with zero manifest edits (the MILESTONES scope line).
    std::string project_root;
    if (payload.contains("project_root") && payload["project_root"].is_string())
        project_root = payload["project_root"].get<std::string>();
    std::vector<std::string> expanded;
    for (const auto& s : srcs) {
        if (!vcpm::glob::has_magic(s)) {
            expanded.push_back(s);
            continue;
        }
        const std::vector<std::string> found =
            vcpm::glob::glob_expand(project_root, s);
        if (found.empty())
            return die("no files match the pattern \"" + s +
                       "\" in \"src\" (a glob matching nothing is an error, "
                       "reported by name)");
        for (const auto& f : found) expanded.push_back(f);
    }

    if (!config.contains("outDir") || !config["outDir"].is_string() ||
        config["outDir"].get<std::string>().empty())
        return die("config field \"outDir\" is required (non-empty string)");
    const std::string out_dir = config["outDir"].get<std::string>();
    std::string compiler = "glslangValidator";
    if (config.contains("compiler")) {
        if (!config["compiler"].is_string() ||
            config["compiler"].get<std::string>().empty())
            return die("config field \"compiler\" must be a non-empty string");
        compiler = config["compiler"].get<std::string>();
    }

    // Semantics in, flags out: the manifest's top-level `optimize` arrives as
    // context.optimize_level (JSON null when absent). The translation lives
    // HERE, so one vcpm.json reads the same on every toolchain.
    std::string optflags;
    if (payload.contains("context") && payload["context"].is_object() &&
        payload["context"].contains("optimize_level") &&
        payload["context"]["optimize_level"].is_number_integer()) {
        const int level = payload["context"]["optimize_level"].get<int>();
        if (level == 0)
            optflags = "-Od";
        else if (level >= 1)
            optflags = "-O";
    }

    // --- stage inference, dedupe, collision -----------------------------------
    // Dedupe: identical src strings collapse (first-seen order preserved —
    // determinism is a law). This is also where a literal src that a glob also
    // matched collapses: expansion happened first, dedupe sees only strings.
    // Distinct sources claiming one output die here, at generation, naming the
    // collision.
    std::vector<std::string> uniq;
    for (const auto& s : expanded) {
        bool dup = false;
        for (const auto& u : uniq)
            if (u == s) { dup = true; break; }
        if (!dup) uniq.push_back(s);
    }

    std::map<std::string, std::vector<std::string>> claimants;
    json edges = json::array();
    for (const auto& src : uniq) {
        const std::string stage = infer_stage(src);
        if (stage.empty())
            return die("cannot infer a GLSL stage from \"" + src +
                       "\" (use a .vert/.frag/.comp extension, a "
                       "<stage>.glsl compound form, or a _stage.glsl stem)");
        const std::string out = output_path(out_dir, src, stage);
        claimants[out].push_back(src);
        json vars = json::object();
        vars["compiler"] = compiler;
        vars["optflags"] = optflags;
        vars["stage"] = stage;
        json edge = json::object();
        edge["outputs"] = json::array({out});
        edge["rule"] = "glsl_compile";
        edge["inputs"] = json::array({src});
        edge["vars"] = vars;
        edges.push_back(std::move(edge));
    }
    for (const auto& kv : claimants) {
        if (kv.second.size() < 2) continue;
        std::string names;
        for (size_t i = 0; i < kv.second.size(); ++i) {
            if (i) names += " and ";
            names += "\"" + kv.second[i] + "\"";
        }
        return die("sources " + names + " claim the same output \"" +
                   kv.first + "\" (distinct sources must produce distinct outputs)");
    }

    // --- the closed response ---------------------------------------------------
    json rules = json::array();
    json required_tools = json::array();
    if (!edges.empty()) {
        json rule = json::object();
        rule["name"] = "glsl_compile";
        rule["command"] = "$compiler -V $optflags -S $stage -o $out $in";
        rule["description"] = "compile GLSL to SPIR-V";
        rules.push_back(std::move(rule));
        // A bare-name compiler rides required_tools (vcpm PATH-probes it before
        // ninja); an absolute-path compiler is trusted — find_on_path cannot
        // resolve absolute paths, so probing one would be a lie.
        if (compiler.find('/') == std::string::npos)
            required_tools.push_back(compiler);
    }

    std::vector<std::string> outs;
    for (const auto& edge : edges)
        for (const auto& o : edge["outputs"])
            outs.push_back(o.get<std::string>());
    std::sort(outs.begin(), outs.end());
    outs.erase(std::unique(outs.begin(), outs.end()), outs.end());
    json exported = json::array();
    for (const auto& o : outs) exported.push_back(o);

    json response = json::object();
    response["api_version"] = 1;
    response["rules"] = std::move(rules);
    response["edges"] = std::move(edges);
    response["exported_outputs"] = std::move(exported);
    response["required_tools"] = std::move(required_tools);

    const std::string text = response.dump() + "\n";
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
    return 0;
}