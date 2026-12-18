// src/vcpm/compdb.hpp — V11: the compile database, born from the build graph.
//
// The LSP contract, in one shape: a JSON array of
//     {"arguments": [...], "directory": "/abs", "file": "/abs"}
// entries — the clangd/VS Code/Neovim convention. The DB FILENAME is law:
// compile_commands.json (probed 2026-12-14 on clangd 23.1.5: exit 0 on a
// clean DB, exit 3 on missing includes — and only when the file bears the
// exact name; a renamed DB is invisible to the language server).
//
// The laws:
//   - Source of truth: `ninja -t compdb` over the freshly emitted build file.
//     vcpm does not guess the compile line — it asks the build system what it
//     would actually run. Provenance over folklore.
//   - Normalization: `file` absolutized against `directory` (ninja reports it
//     root-relative, as written in the build file); the command split
//     quote-aware into `arguments`; the -MMD/-MF depfile debris stripped (the
//     depfile is ninja's header-tracking mechanism, not the language server's
//     business); semantic flags (-std, -D, -I, -isystem) survive verbatim.
//   - Determinism: stable-sorted by absolute file path; dump(2) + "\n" —
//     byte-identical across runs and across every entry point (build, test,
//     run, compdb). ONE LAW, EVERY ENTRY.
//   - Totality: render() never throws; malformed input yields an honest error
//     result, never a crash and never a silently truncated DB.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vcpm::compdb {

// Quote-aware shell split: whitespace separates tokens; single/double quotes
// protect their contents (shell semantics: -DMSG="hello world" is ONE token).
// TOTAL: never throws.
inline std::vector<std::string> split_command_line(std::string_view cmdline) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < cmdline.size()) {
        while (i < cmdline.size() &&
               std::isspace(static_cast<unsigned char>(cmdline[i])))
            ++i;
        if (i >= cmdline.size()) break;
        std::string tok;
        while (i < cmdline.size()) {
            const char c = cmdline[i];
            if (std::isspace(static_cast<unsigned char>(c))) break;
            if (c == '\'' || c == '"') {
                const char q = c;
                ++i;
                while (i < cmdline.size() && cmdline[i] != q)
                    tok.push_back(cmdline[i++]);
                if (i < cmdline.size()) ++i; // consume the closing quote
            } else {
                tok.push_back(c);
                ++i;
            }
        }
        out.push_back(std::move(tok));
    }
    return out;
}

// Strips the depfile debris the emitter bakes into rule cxx: -MMD, and -MF
// (split form: "-MF <path>" — the path token goes with it; joined form:
// "-MF<path>"). The language server wants the SEMANTIC flags, not the build
// system's header-tracking plumbing.
inline std::vector<std::string> strip_depfile_flags(
        const std::vector<std::string>& toks) {
    std::vector<std::string> out;
    out.reserve(toks.size());
    for (size_t i = 0; i < toks.size(); ++i) {
        if (toks[i] == "-MMD") continue;
        if (toks[i].rfind("-MF", 0) == 0) {
            if (toks[i].size() == 3 && i + 1 < toks.size()) ++i; // eat -MF's path
            continue;
        }
        out.push_back(toks[i]);
    }
    return out;
}

struct render_result {
    bool ok = false;
    std::string text;   // the final DB bytes: dump(2) + "\n"
    std::string error;  // honest diagnostic when !ok
    size_t entries = 0; // entries rendered
};

// Normalizes one ninja compdb entry: {command, directory, file, output} ->
// {arguments, directory, file}. `file` is absolutized against `directory`;
// `output` is dropped (the DB speaks compile inputs, not build products);
// the command becomes the quote-aware-split `arguments` array, minus the
// depfile debris. Schema-driven validation applied to ninja's own output:
// a missing/ill-typed member is an honest error, not a silent hole.
inline nlohmann::json normalize_entry(const nlohmann::json& e, size_t index,
                                      std::string& error) {
    if (!e.is_object()) {
        error = "compdb entry " + std::to_string(index) + " is not an object";
        return nlohmann::json();
    }
    const auto want_string = [&](const char* key) -> std::string {
        if (!e.contains(key) || !e[key].is_string()) {
            error = std::string("compdb entry ") + std::to_string(index) +
                    " lacks a string \"" + key + "\"";
            return std::string();
        }
        return e[key].get<std::string>();
    };
    const std::string dir = want_string("directory");
    if (!error.empty()) return nlohmann::json();
    const std::string file = want_string("file");
    if (!error.empty()) return nlohmann::json();
    const std::string command = want_string("command");
    if (!error.empty()) return nlohmann::json();

    std::string abs_file = file;
    if (!abs_file.empty() && abs_file[0] != '/' && !dir.empty())
        abs_file = (std::filesystem::path(dir) / file).string();

    nlohmann::json arguments = nlohmann::json::array();
    for (const auto& t : strip_depfile_flags(split_command_line(command)))
        arguments.push_back(t);

    nlohmann::json entry = nlohmann::json::object();
    entry["arguments"] = std::move(arguments);
    entry["directory"] = dir;
    entry["file"] = std::move(abs_file);
    return entry;
}

// Renders the final DB text from `ninja -t compdb` output: parse, normalize
// every entry, stable-sort by absolute file path, dump(2) + "\n". TOTAL:
// every input yields a consistent result; malformed input produces an error,
// never a throw and never a half-written artifact.
inline render_result render(std::string_view compdb_json) {
    render_result rr;
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(std::string(compdb_json));
    } catch (const std::exception& ex) {
        rr.error = std::string("ninja compdb output did not parse: ") + ex.what();
        return rr;
    }
    if (!parsed.is_array()) {
        rr.error = "ninja compdb output was not a JSON array";
        return rr;
    }

    std::vector<nlohmann::json> entries;
    entries.reserve(parsed.size());
    for (size_t i = 0; i < parsed.size(); ++i) {
        std::string error;
        auto entry = normalize_entry(parsed[i], i, error);
        if (!error.empty()) {
            rr.error = error;
            return rr;
        }
        entries.push_back(std::move(entry));
    }

    // Stable sort by absolute file path: determinism is a law, and stability
    // keeps ninja's own order for any duplicate source (same TU, two targets).
    std::stable_sort(entries.begin(), entries.end(),
                     [](const nlohmann::json& a, const nlohmann::json& b) {
                         return a.at("file").get<std::string>() <
                                b.at("file").get<std::string>();
                     });

    nlohmann::json arr = nlohmann::json::array();
    for (auto& e : entries) arr.push_back(std::move(e));
    rr.text = arr.dump(2) + "\n";
    rr.entries = entries.size();
    rr.ok = true;
    return rr;
}

} // namespace vcpm::compdb