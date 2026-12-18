// src/vcpm/template.hpp — V20-R2: THE ZERO-DEPENDENCY MULTI-FILE TEMPLATE
// ENGINE.
//
// The IR (export_ir.hpp) is the contract; the templates are the voice. A
// bundle is a DIRECTORY: bundle.json (the closed-shape file map) + the
// template files. THE COMMANDER'S LAW: no template lives in this repo —
// templates ride a separate repo with separate maintainers
// (~/.local/share/vcpm/templates on an average install;
// $VCPM_TEMPLATE_PATH for foreign locations). The engine resolves at
// RUNTIME; an absent bundle dies honestly naming the search path.
//
// THE SYNTAX (Handlebars lineage, vcpm's own closed set):
//   {{path.to.value}}          interpolation — dot paths; "." = the item
//   {{#each path}}…{{/each}}   iteration — the item becomes the context
//                              (nesting-aware matching)
//   {{#if path}}…{{/if}}       truthiness — non-empty string/array/true
//   {{expr | filter}}          filters: xml, plist, winpath, posixpath
//
// THE HONESTY LAW: a missing path interpolates to the EMPTY string (the
// Handlebars law) and iterates ZERO times; a path that EXISTS but is the
// wrong shape (#each on a non-array, interpolating an object) is an ERROR
// — a template bug dies with its words, never as a silent mystery.
#pragma once

#include "json.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace vcpm::template_engine {

namespace fs = std::filesystem;

struct render_result {
    bool ok = false;
    std::string text;
    std::string error; // origin-free (the CLI is the sole prefixer)
};

namespace detail {

inline std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

} // namespace detail

// THE PATH LAW: dot-separated segments walked through the context object.
// "." resolves to the context ITSELF (the #each item). A missing segment
// (or an empty one, or a walk into a non-object) yields nullptr — the
// caller decides the honesty (empty interpolation vs zero iterations vs
// error). Array INDEX syntax is not a citizen (R2): arrays ride #each.
inline const nlohmann::json* resolve(const nlohmann::json& ctx,
                                     const std::string& path) {
    if (path.empty()) return nullptr;
    if (path == ".") return &ctx;
    const nlohmann::json* cur = &ctx;
    size_t start = 0;
    while (true) {
        const size_t dot = path.find('.', start);
        const std::string seg = path.substr(
            start,
            dot == std::string::npos ? std::string::npos : dot - start);
        if (seg.empty()) return nullptr;
        if (!cur->is_object()) return nullptr;
        const auto it = cur->find(seg);
        if (it == cur->end()) return nullptr;
        cur = &(*it);
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return cur;
}

namespace detail {

inline bool truthy(const nlohmann::json& v) {
    if (v.is_string()) return !v.get<std::string>().empty();
    if (v.is_array()) return !v.empty();
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return v.get<double>() != 0.0;
    return false; // null (and objects: a container is no truth value)
}

// Scalar rendering only — the caller rejects containers BEFORE this
// (interpolating an object is a template bug, and bugs die with words).
inline std::string scalar_to_string(const nlohmann::json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number()) return v.dump();
    return ""; // null → the empty string
}

inline std::string filter_apply(const std::string& val,
                                const std::string& filter) {
    if (filter == "xml") {
        std::string o;
        for (char c : val) {
            switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&apos;"; break;
            default: o += c;
            }
        }
        return o;
    }
    if (filter == "plist") {
        // OpenStep/XML plist string escaping: backslash + quote FIRST
        // (they escape the escapers), then the XML three.
        std::string o;
        for (char c : val) {
            switch (c) {
            case '\\': o += "\\\\"; break;
            case '"': o += "\\\""; break;
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            default: o += c;
            }
        }
        return o;
    }
    if (filter == "winpath") {
        std::string o = val;
        for (auto& c : o)
            if (c == '/') c = '\\';
        return o;
    }
    if (filter == "posixpath") {
        std::string o = val;
        for (auto& c : o)
            if (c == '\\') c = '/';
        return o;
    }
    return ""; // unreachable: the caller validates the filter name first
}

// THE SECTION LAW — find the MATCHING close tag (nesting-aware): scan
// "{{...}}" tokens from `from`; depth counts same-kind opens; the depth-0
// close is the match. Returns its open position + the position AFTER its
// "}}" (npos = no match).
inline size_t find_section(const std::string& tmpl, size_t from,
                           const std::string& kind, size_t& match_end) {
    int depth = 1;
    size_t scan = from;
    const std::string open_tok = "#";
    while (scan != std::string::npos) {
        const size_t o = tmpl.find("{{", scan);
        if (o == std::string::npos) return std::string::npos;
        const size_t c = tmpl.find("}}", o + 2);
        if (c == std::string::npos) return std::string::npos;
        const std::string tag =
            trim(tmpl.substr(o + 2, c - o - 2));
        if (tag.rfind(open_tok + kind, 0) == 0) {
            ++depth;
        } else if (tag.rfind("/" + kind, 0) == 0) {
            if (--depth == 0) {
                match_end = c + 2;
                return o;
            }
        }
        scan = c + 2;
    }
    return std::string::npos;
}

inline render_result render_body(std::vector<const nlohmann::json*>& ctx,
                                 const std::string& tmpl) {
    std::string out;
    size_t i = 0;
    while (i < tmpl.size()) {
        const size_t open = tmpl.find("{{", i);
        if (open == std::string::npos) {
            out += tmpl.substr(i);
            break;
        }
        out += tmpl.substr(i, open - i);
        const size_t close = tmpl.find("}}", open + 2);
        if (close == std::string::npos)
            return {false, "",
                    "unclosed '{{' at offset " + std::to_string(open)};
        const std::string tag = trim(tmpl.substr(open + 2, close - open - 2));

        if (tag.rfind("#each ", 0) == 0) {
            const std::string path = trim(tag.substr(6));
            size_t match_end = std::string::npos;
            const size_t match =
                find_section(tmpl, close + 2, "each", match_end);
            if (match == std::string::npos)
                return {false, "",
                        "'#each " + path + "' has no matching '{{/each}}'"};
            const nlohmann::json* arr = resolve(*ctx.back(), path);
            if (arr != nullptr) {
                if (!arr->is_array())
                    return {false, "",
                            "'#each " + path + "' is not an array"};
                for (const auto& item : *arr) {
                    ctx.push_back(&item);
                    const auto sub = render_body(
                        ctx, tmpl.substr(close + 2, match - close - 2));
                    if (!sub.ok) return sub;
                    out += sub.text;
                    ctx.pop_back();
                }
            }
            // A missing path iterates ZERO times (the honest empty).
            i = match_end;
            continue;
        }
        if (tag.rfind("#if ", 0) == 0) {
            const std::string path = trim(tag.substr(4));
            size_t match_end = std::string::npos;
            const size_t match =
                find_section(tmpl, close + 2, "if", match_end);
            if (match == std::string::npos)
                return {false, "",
                        "'#if " + path + "' has no matching '{{/if}}'"};
            const nlohmann::json* v = resolve(*ctx.back(), path);
            if (v != nullptr && truthy(*v)) {
                const auto sub = render_body(
                    ctx, tmpl.substr(close + 2, match - close - 2));
                if (!sub.ok) return sub;
                out += sub.text;
            }
            i = match_end;
            continue;
        }
        if (tag == "/each" || tag == "/if")
            return {false, "", "stray '{{" + tag + "}}'"};
        if (tag.empty())
            return {false, "", "empty '{{}}' at offset " +
                                   std::to_string(open)};

        // THE INTERPOLATION — "expr | filter | filter".
        std::vector<std::string> parts;
        {
            size_t start = 0;
            while (true) {
                const size_t bar = tag.find('|', start);
                parts.push_back(trim(tag.substr(
                    start,
                    bar == std::string::npos ? std::string::npos
                                             : bar - start)));
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
        }
        const std::string& path = parts[0];
        const nlohmann::json* v = resolve(*ctx.back(), path);
        std::string val;
        if (v == nullptr) {
            val.clear(); // the missing path: the empty string
        } else if (v->is_object() || v->is_array()) {
            return {false, "",
                    "cannot interpolate '{{" + tag +
                        "}}' — an object/array has no string shape"};
        } else {
            val = detail::scalar_to_string(*v);
        }
        for (size_t k = 1; k < parts.size(); ++k) {
            const std::string& f = parts[k];
            if (f != "xml" && f != "plist" && f != "winpath" &&
                f != "posixpath")
                return {false, "", "unknown filter '" + f + "'"};
            val = detail::filter_apply(val, f);
        }
        out += val;
        i = close + 2;
    }
    return {true, out, ""};
}

} // namespace detail

// THE ENTRY POINT — render a template against a context (the IR root, or
// a per-target item for "each" files).
inline render_result render(const nlohmann::json& ctx,
                            const std::string& tmpl) {
    std::vector<const nlohmann::json*> stack{&ctx};
    return detail::render_body(stack, tmpl);
}

// --- THE BUNDLE -------------------------------------------------------------

struct bundle_file {
    std::string out;    // the output-path PATTERN (rendered per context)
    std::string tmpl;   // the template file (bundle-relative)
    std::string each;   // "" = project-level (context = the IR root);
                        // otherwise an IR array path (context = each item)
};

struct bundle {
    std::vector<bundle_file> files;
};

struct bundle_result {
    bool ok = false;
    bundle b;
    std::string error; // origin-free
};

// THE CLOSED SHAPE: {"files": [{"out": str, "template": str, "each"?:
// str}]} — unknown fields die (the schema law, bundle edition); a missing
// "template" dies (a file without a template is a lie); a template file
// that does not EXIST dies at load (fail fast, no half-rendered bundles).
inline bundle_result load_bundle(const fs::path& dir) {
    const fs::path bp = dir / "bundle.json";
    std::ifstream in(bp, std::ios::binary);
    if (!in)
        return {false, {}, "cannot open " + bp.string()};
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto pr = vcpm::json::parse(ss.str(), bp.string());
    if (!pr.ok) {
        const auto& e = pr.errors[0];
        return {false, {},
                "bundle.json:" + std::to_string(e.line) + ":" +
                    std::to_string(e.col) + ": " + e.message};
    }
    const auto& v = pr.value;
    if (!v.is_object())
        return {false, {}, "bundle.json must be a JSON object"};
    for (auto it = v.begin(); it != v.end(); ++it)
        if (it.key() != "files")
            return {false, {}, "unknown bundle field \"" + it.key() + "\""};
    if (!v.contains("files") || !v["files"].is_array())
        return {false, {}, "\"files\" must be an array"};
    bundle_result br;
    br.ok = true;
    for (const auto& f : v["files"]) {
        if (!f.is_object())
            return {false, {}, "each \"files\" entry must be an object"};
        for (auto it = f.begin(); it != f.end(); ++it) {
            const std::string& k = it.key();
            if (k != "out" && k != "template" && k != "each")
                return {false, {},
                        "unknown file field \"" + k + "\""};
        }
        if (!f.contains("out") || !f["out"].is_string())
            return {false, {}, "\"out\" is required (a string)"};
        if (!f.contains("template") || !f["template"].is_string())
            return {false, {},
                    "file \"" + f.value("out", "?") +
                        "\": \"template\" is required (a string)"};
        bundle_file bf;
        bf.out = f["out"].get<std::string>();
        bf.tmpl = f["template"].get<std::string>();
        if (f.contains("each")) {
            if (!f["each"].is_string())
                return {false, {}, "\"each\" must be a string"};
            bf.each = f["each"].get<std::string>();
        }
        if (!fs::is_regular_file(dir / bf.tmpl))
            return {false, {},
                    "template file missing: " + bf.tmpl};
        br.b.files.push_back(bf);
    }
    if (br.b.files.empty())
        return {false, {}, "\"files\" is empty — a bundle of nothing"};
    return br;
}

// THE SEARCH LAW: --template-dir (the bundle dir ITSELF — explicit
// intent, no silent fallthrough) > $VCPM_TEMPLATE_PATH/<ide> >
// ~/.local/share/vcpm/templates/<ide> (the average install). Absent:
// the honest death naming every location searched.
struct find_result {
    bool ok = false;
    fs::path dir;
    std::string searched; // the honest description (error text, origin-free)
};

inline find_result find_bundle(const std::string& ide,
                               const std::string& flag_dir) {
    if (!flag_dir.empty()) {
        const fs::path p(flag_dir);
        if (fs::is_regular_file(p / "bundle.json"))
            return {true, p, ""};
        return {false, {},
                "no bundle.json in --template-dir '" + flag_dir + "'"};
    }
    std::vector<std::string> searched;
    if (const char* env = std::getenv("VCPM_TEMPLATE_PATH");
        env != nullptr && *env != '\0') {
        const fs::path p = fs::path(env) / ide;
        if (fs::is_regular_file(p / "bundle.json"))
            return {true, p, ""};
        searched.push_back("$VCPM_TEMPLATE_PATH (" + p.string() +
                           ": no bundle.json)");
    } else {
        searched.push_back("$VCPM_TEMPLATE_PATH (unset)");
    }
    if (const char* home = std::getenv("HOME"); home != nullptr &&
                                       *home != '\0') {
        const fs::path p =
            fs::path(home) / ".local/share/vcpm/templates" / ide;
        if (fs::is_regular_file(p / "bundle.json"))
            return {true, p, ""};
        searched.push_back("~/.local/share/vcpm/templates (" +
                           p.string() + ": no bundle.json)");
    } else {
        searched.push_back("~/.local/share/vcpm/templates (no $HOME)");
    }
    std::string desc = "no '" + ide + "' template bundle found — searched: ";
    for (size_t i = 0; i < searched.size(); ++i) {
        if (i) desc += "; ";
        desc += searched[i];
    }
    return {false, {}, desc};
}

} // namespace vcpm::template_engine