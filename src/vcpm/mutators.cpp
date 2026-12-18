// src/vcpm/mutators.cpp `vcpm add` / `vcpm remove` dependency mutators.
//
// vcpm.json keeps its bytes. A new member
// rides as ONE contiguous insertion into the raw text; an excision rides the
// member's byte range out. Every OTHER byte survives, the formatting and key
// order persist, and a blocked mutation never touches the disk at all. The
// scanner reads text nlohmann ALREADY parsed (the grammar is guaranteed; the
// scan only locates byte ranges). If a scan ever disagrees with the parser (it
// cannot, on accepted input), the mutation dies with an honest internal error
// and ZERO disk mutation.
#include "vcpm/mutators.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "vcpm/cli_util.hpp"
#include "vcpm/license_gate.hpp"
#include "vcpm/licenses.hpp"
#include "vcpm/manifest.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

using vcpm::lic::license_policy_violation;
using vcpm::lic::prov_graph;
using vcpm::lic::prov_node;

namespace {

// Decodes a JSON string literal (surrounding quotes included): the full
// escape set, \uXXXX with surrogate pairs folded to UTF-8. Hand-rolled hex —
// the total-parser law extends to the mutator (no throws, ever).
std::string json_string_decode(const std::string& lit) {
    std::string out;
    const auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    const auto utf8 = [&out](unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    };
    for (size_t i = 1; i + 1 < lit.size(); ++i) {
        if (lit[i] != '\\') {
            out += lit[i];
            continue;
        }
        if (i + 1 >= lit.size()) break; // unterminated escape so stop, honestly
        const char e = lit[++i];
        switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (i + 4 >= lit.size()) break;
                unsigned cp = 0;
                bool ok = true;
                for (int k = 1; k <= 4; ++k) {
                    const int d = hexval(lit[i + k]);
                    if (d < 0) {
                        ok = false;
                        break;
                    }
                    cp = cp * 16 + static_cast<unsigned>(d);
                }
                if (!ok) break;
                // Surrogate pair: a high surrogate followed by \uDC00-\uDFFF
                // folds into ONE code point.
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 10 < lit.size() &&
                    lit[i + 5] == '\\' && lit[i + 6] == 'u') {
                    unsigned lo = 0;
                    bool lok = true;
                    for (int k = 0; k < 4; ++k) {
                        const int d = hexval(lit[i + 7 + k]);
                        if (d < 0) {
                            lok = false;
                            break;
                        }
                        lo = lo * 16 + static_cast<unsigned>(d);
                    }
                    if (lok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i += 10; // consume the low surrogate's \uXXXX
                    }
                }
                utf8(cp);
                break;
            }
            default: out += e; break; // unknown escape: the char itself (total)
        }
    }
    return out;
}

// Encodes a string as a JSON string literal (quotes + escapes from nlohmann's
// own encoder; the mutator never hand-rolls escaping of VALUES).
std::string json_string_encode(const std::string& s) {
    return nlohmann::json(s).dump();
}

// One member of a JSON object in DOCUMENT order, with its raw byte span.
struct raw_member {
    std::string key;    // decoded key (escapes resolved)
    size_t key_start;   // the key's opening quote
    size_t value_start; // the value's first byte
    size_t value_end;   // one PAST the value's last byte
    size_t colon_gap;   // bytes between the key's colon and the value — the
                        // style oracle: non-empty = the file pretty-prints
};

// Scans a JSON string literal at t[p] (the opening quote): returns one past
// the closing quote, npos if unterminated. Escapes are skipped, never parsed.
size_t scan_string_end(const std::string& t, size_t p) {
    for (size_t i = p + 1; i < t.size(); ++i) {
        if (t[i] == '\\') {
            ++i;
            continue;
        }
        if (t[i] == '"') return i + 1;
    }
    return std::string::npos;
}

// Scans the JSON value starting at t[p]: returns one past its last byte.
// Strings, {}[] nesting (string-aware), literals, and numbers — the grammar
// nlohmann already accepted, so a parsed manifest's text always scans.
size_t scan_value(const std::string& t, size_t p) {
    if (p >= t.size()) return std::string::npos;
    const char c = t[p];
    if (c == '"') return scan_string_end(t, p);
    if (c == '{' || c == '[') {
        size_t depth = 0;
        for (size_t i = p; i < t.size(); ++i) {
            if (t[i] == '"') {
                const size_t end = scan_string_end(t, i);
                if (end == std::string::npos) return std::string::npos;
                // end is ONE PAST the closing quote; the for's ++i must land
                // AT end — so i takes end-1 (the first attempt set i=end and
                // the ++i swallowed the ']' or '}' right after the string,
                // under-counting the depth; the pretty fixture passed only
                // because its newline absorbed the skip).
                i = end - 1;
                continue;
            }
            if (t[i] == '{' || t[i] == '[') ++depth;
            else if (t[i] == '}' || t[i] == ']') {
                if (depth == 0) return std::string::npos; // stray close
                if (--depth == 0) return i + 1;
            }
        }
        return std::string::npos;
    }
    if (c == 't')
        return t.compare(p, 4, "true") == 0 ? p + 4 : std::string::npos;
    if (c == 'n')
        return t.compare(p, 4, "null") == 0 ? p + 4 : std::string::npos;
    if (c == 'f')
        return t.compare(p, 5, "false") == 0 ? p + 5 : std::string::npos;
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t i = p;
        if (t[i] == '-') ++i;
        while (i < t.size()) {
            const char d = t[i];
            if ((d >= '0' && d <= '9') || d == '.' || d == 'e' || d == 'E' ||
                d == '+' || d == '-')
                ++i;
            else
                break;
        }
        return i;
    }
    return std::string::npos;
}

// Scans the object whose '{' sits at t[open]. Fills members (document order)
// and close (the matching '}'). False = malformed (impossible on nlohmann-
// accepted text; the caller dies with an honest internal error either way).
bool scan_object_members(const std::string& t, size_t open,
                         std::vector<raw_member>& members, size_t& close) {
    if (open >= t.size() || t[open] != '{') return false;
    const auto ws = [&t](size_t& i) {
        while (i < t.size() &&
               (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r'))
            ++i;
    };
    size_t i = open + 1;
    ws(i);
    if (i < t.size() && t[i] == '}') {
        close = i;
        return true; // the empty object
    }
    for (;;) {
        ws(i);
        if (i >= t.size() || t[i] != '"') return false;
        const size_t key_start = i;
        const size_t key_end = scan_string_end(t, i);
        if (key_end == std::string::npos) return false;
        i = key_end;
        ws(i);
        if (i >= t.size() || t[i] != ':') return false;
        ++i;
        const size_t gap_start = i;
        ws(i);
        const size_t gap = i - gap_start;
        const size_t vend = scan_value(t, i);
        if (vend == std::string::npos) return false;
        raw_member m;
        m.key = json_string_decode(t.substr(key_start, key_end - key_start));
        m.key_start = key_start;
        m.value_start = i;
        m.value_end = vend;
        m.colon_gap = gap;
        members.push_back(std::move(m));
        i = vend;
        ws(i);
        if (i >= t.size()) return false;
        if (t[i] == ',') {
            ++i;
            continue;
        }
        if (t[i] == '}') {
            close = i;
            return true;
        }
        return false;
    }
}

// The column indent of the line holding text[at]: the whitespace run just
// before the token, but ONLY when that run contains a newline (the token
// starts its line). No newline in the run = the token shares its line with
// preceding content — compact style, empty indent.
std::string line_indent(const std::string& t, size_t at) {
    size_t b = at;
    while (b > 0 && (t[b - 1] == ' ' || t[b - 1] == '\t')) --b;
    if (b > 0 && t[b - 1] == '\n') return t.substr(b, at - b);
    return "";
}

// What `vcpm add` declares: the vcpkg channel (spec), or a source (git/path/
// registry), optionally scoped.
struct new_dep {
    std::string name;
    std::string spec;     // the vcpkg version spec (empty for a source dep)
    std::string git;      // the git URL (empty for vcpkg/path/registry)
    std::string pin;      // the tag/rev value (git only)
    bool pin_is_tag;
    std::string path;     // the path dep's directory
    std::string registry; // the registry dep's declared registry
    std::string package;  // the registry dep's package name in it
    std::string scope;    // the open-vocabulary scope ("" = unscoped)
};

// The value text for the new member, in the file's own style. Strings are
// style-agnostic; the source objects carry their home's colon spacing.
// THE UNSCOPED VCPKG DEP stays the string form (the twin of the old wire
// shape); the scope member is what lifts it into the object form. The scope
// rides LAST in every object (it is the modifier).
std::string dep_value_text(const new_dep& dep, bool pretty) {
    const char* colon = pretty ? ": " : ":";
    const char* sep = pretty ? ", " : ",";
    if (dep.scope.empty() && dep.git.empty() && dep.path.empty() &&
        dep.registry.empty())
        return json_string_encode(dep.spec);
    std::string v = "{";
    bool first = true;
    const auto add = [&v, &first, colon, sep](const std::string& key,
                                              const std::string& val) {
        if (!first) v += sep;
        first = false;
        v += "\"" + key + "\"" + colon + val;
    };
    if (!dep.git.empty()) {
        add("git", json_string_encode(dep.git));
        if (!dep.pin.empty())
            add(dep.pin_is_tag ? "tag" : "rev", json_string_encode(dep.pin));
    } else if (!dep.path.empty()) {
        add("path", json_string_encode(dep.path));
    } else if (!dep.registry.empty()) {
        add("registry", json_string_encode(dep.registry));
        add("package", json_string_encode(dep.package));
    } else if (!dep.spec.empty()) {
        // The version spec in object clothing (a scoped vcpkg dep).
        add("spec", json_string_encode(dep.spec));
    }
    if (!dep.scope.empty())
        add("scope", json_string_encode(dep.scope));
    v += "}";
    return v;
}

// THE FORMATTING LAW's one insertion: place "name": <value> into the
// manifest text's deps object (creating the deps field when absent). Every
// original byte survives; the insertion is ONE contiguous string. Returns
// false (with an honest err) when the scan cannot place the member — the
// caller then dies with ZERO disk mutation.
bool mutate_manifest_add(const std::string& t, const new_dep& dep,
                         std::string& out, std::string& err) {
    // The root object: the first non-whitespace byte must be '{' (a validated
    // manifest always is).
    size_t p = 0;
    while (p < t.size() &&
           (t[p] == ' ' || t[p] == '\t' || t[p] == '\n' || t[p] == '\r'))
        ++p;
    if (p >= t.size() || t[p] != '{') {
        err = "manifest root is not a JSON object";
        return false;
    }
    std::vector<raw_member> root_members;
    size_t root_close = 0;
    if (!scan_object_members(t, p, root_members, root_close)) {
        err = "manifest root object failed to scan (internal)";
        return false;
    }
    if (root_close >= t.size() || t[root_close] != '}') {
        err = "root object scan disagrees with the text (internal)";
        return false;
    }

    // The style oracle: the FIRST member's colon gap. A validated manifest
    // always has members (the schema requires a name), but the empty root is
    // handled honestly anyway (totality).
    const bool root_pretty = !root_members.empty() &&
                             root_members[0].colon_gap > 0;
    const std::string root_indent =
        root_members.empty() ? std::string()
                             : line_indent(t, root_members.back().key_start);

    // Find the deps member (the DECODED key — an escaped spelling resolves).
    const raw_member* deps_m = nullptr;
    for (const auto& m : root_members)
        if (m.key == "deps") {
            deps_m = &m;
            break;
        }

    if (deps_m == nullptr) {
        // No deps field: append the new one after the root's last member —
        // key order preserved, the new field LAST.
        std::string deps_value;
        if (root_pretty) {
            // The value object rides the root's own line structure.
            deps_value = "{\n" + root_indent + "  " +
                         json_string_encode(dep.name) + ": " +
                         dep_value_text(dep, true) + "\n" + root_indent + "}";
        } else {
            deps_value = "{" + json_string_encode(dep.name) + ":" +
                         dep_value_text(dep, false) + "}";
        }
        std::string member = "\"deps\"";
        member += root_pretty ? ": " : ":";
        member += deps_value;
        if (root_members.empty()) {
            // The degenerate empty root (a validated manifest never is —
            // totality handles it anyway): the field goes right after '{'.
            out = t.substr(0, p + 1) + member + t.substr(p + 1);
            return true;
        }
        const size_t ins_at = root_members.back().value_end;
        const std::string ins =
            (root_pretty ? ",\n" + root_indent : std::string(",")) + member;
        out = t.substr(0, ins_at) + ins + t.substr(ins_at);
        return true;
    }

    // The deps field exists. Scan its object.
    std::vector<raw_member> deps_members;
    size_t deps_close = 0;
    const size_t deps_open = deps_m->value_start;
    if (deps_open >= t.size() || t[deps_open] != '{') {
        err = "the deps field is not a JSON object (internal)";
        return false;
    }
    if (!scan_object_members(t, deps_open, deps_members, deps_close)) {
        err = "the deps object failed to scan (internal)";
        return false;
    }
    if (deps_close >= t.size() || t[deps_close] != '}') {
        err = "deps object scan disagrees with the text (internal)";
        return false;
    }

    if (deps_members.empty()) {
        // The empty object receives the member in place. Its own inner
        // whitespace is the style oracle: a newline inside = the object
        // pretty-prints (the member joins its line structure); otherwise
        // compact. (Well-formedness guarantees the inner span is pure
        // whitespace — the object is empty.)
        const std::string inner =
            t.substr(deps_open + 1, deps_close - deps_open - 1);
        const size_t nl = inner.find_last_of('\n');
        std::string ins;
        if (nl != std::string::npos) {
            const std::string close_indent = inner.substr(nl + 1);
            ins = "\n" + close_indent + "  " + json_string_encode(dep.name) +
                  ": " + dep_value_text(dep, true);
        } else {
            ins = json_string_encode(dep.name) + ":" +
                  dep_value_text(dep, false);
        }
        out = t.substr(0, deps_open + 1) + ins + t.substr(deps_open + 1);
        return true;
    }

    // Non-empty: the member appends after the last one, in the object's own
    // style (the first member's colon gap) and indent (the last member's
    // line).
    const bool pretty = deps_members[0].colon_gap > 0;
    const std::string indent = line_indent(t, deps_members.back().key_start);
    std::string ins = pretty ? ",\n" + indent : std::string(",");
    ins += json_string_encode(dep.name);
    ins += pretty ? ": " : ":";
    ins += dep_value_text(dep, pretty);
    const size_t ins_at = deps_members.back().value_end;
    out = t.substr(0, ins_at) + ins + t.substr(ins_at);
    return true;
}

// THE EXCISION LAW: the member's byte range rides out — its separating comma
// and the whitespace that would dangle — and every OTHER byte is preserved.
//   - the ONLY member: the object's entire inner span rides out — `{}`;
//   - the FIRST member (of two or more): [key_start, next key_start) — the
//     comma after it + the whitespace up to the next member ride out;
//   - otherwise: [previous value's end, this value's end) — the comma BEFORE
//     it + the whitespace + the member ride out.
// Returns false (with an honest err) when the scan cannot place the excision;
// the caller then dies with ZERO disk mutation.
bool mutate_manifest_remove(const std::string& t, const std::string& name,
                            std::string& out, std::string& err) {
    // The root object: the first non-whitespace byte must be '{'.
    size_t p = 0;
    while (p < t.size() &&
           (t[p] == ' ' || t[p] == '\t' || t[p] == '\n' || t[p] == '\r'))
        ++p;
    if (p >= t.size() || t[p] != '{') {
        err = "manifest root is not a JSON object";
        return false;
    }
    std::vector<raw_member> root_members;
    size_t root_close = 0;
    if (!scan_object_members(t, p, root_members, root_close)) {
        err = "manifest root object failed to scan (internal)";
        return false;
    }
    if (root_close >= t.size() || t[root_close] != '}') {
        err = "root object scan disagrees with the text (internal)";
        return false;
    }

    // The deps member (the DECODED key).
    const raw_member* deps_m = nullptr;
    for (const auto& m : root_members)
        if (m.key == "deps") {
            deps_m = &m;
            break;
        }
    if (deps_m == nullptr) {
        err = "the manifest has no deps field (internal)";
        return false;
    }

    // Scan the deps object.
    std::vector<raw_member> deps_members;
    size_t deps_close = 0;
    const size_t deps_open = deps_m->value_start;
    if (deps_open >= t.size() || t[deps_open] != '{') {
        err = "the deps field is not a JSON object (internal)";
        return false;
    }
    if (!scan_object_members(t, deps_open, deps_members, deps_close)) {
        err = "the deps object failed to scan (internal)";
        return false;
    }
    if (deps_close >= t.size() || t[deps_close] != '}') {
        err = "deps object scan disagrees with the text (internal)";
        return false;
    }

    // Find the member to remove (the DECODED key).
    size_t idx = std::string::npos;
    for (size_t i = 0; i < deps_members.size(); ++i)
        if (deps_members[i].key == name) {
            idx = i;
            break;
        }
    if (idx == std::string::npos) {
        err = "the deps object does not carry \"" + name + "\" (internal)";
        return false;
    }

    size_t exc_b, exc_e; // the byte range to excise
    if (deps_members.size() == 1) {
        // The ONLY member: the object's entire inner span rides out — {}.
        exc_b = deps_open + 1;
        exc_e = deps_close;
    } else if (idx == 0) {
        // The FIRST member (of two or more): the comma after it + the
        // whitespace up to the next member's key ride out.
        exc_b = deps_members[0].key_start;
        exc_e = deps_members[1].key_start;
    } else {
        // Not the first: the comma BEFORE it + the whitespace + the member
        // ride out (the previous value's end connects to what follows).
        exc_b = deps_members[idx - 1].value_end;
        exc_e = deps_members[idx].value_end;
    }
    out = t.substr(0, exc_b) + t.substr(exc_e);
    return true;
}

} // namespace

// `vcpm add <name>[@<spec>] [--git <url> [--tag <t> | --rev <r>]]
// [--path <dir>] [vcpm.json]` — THE DEPENDENCY MUTATOR.
//
// THE PRE-CHECK runs BEFORE any byte lands: the licensePolicy evaluates the
// new dep's evidence (the installed port / the native package / honest
// NOASSERTION — the SAME channels and failure modes as the gate), and a
// violation dies with ZERO disk mutation. THE SELF-CHECK guards the write:
// the mutated text must re-parse, re-validate, AND carry the new dep.
//
// THE LOCK IS INSTALL'S JURISDICTION — add declares; the lock records what
// RESOLVED (a version from vcpkg's status file, a rev from git rev-parse),
// and an unresolved version is a fabrication the honor law forbids.
int cmd_add(int argc, char** argv) {
    std::string git_url, tag, rev, path_dir, registry, package;
    std::string scope;     // the open-vocabulary scope
    bool dev_flag = false; // --dev IS --scope dev
    std::vector<std::string> positional;
    const auto require_value = [](const std::string& flag,
                                  const std::string& v) {
        if (v.empty()) {
            std::fprintf(stderr,
                         "vcpm: error: flag '%s' requires a non-empty value\n",
                         flag.c_str());
            return false;
        }
        return true;
    };
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--git" || a == "--tag" || a == "--rev" || a == "--path" ||
            a == "--registry" || a == "--package" || a == "--scope") {
            if (i + 1 >= argc) {
                std::fprintf(stderr,
                             "vcpm: error: flag '%s' requires a value\n",
                             a.c_str());
                return 1;
            }
            std::string& into = (a == "--git")        ? git_url
                                : (a == "--tag")      ? tag
                                : (a == "--rev")      ? rev
                                : (a == "--path")     ? path_dir
                                : (a == "--registry") ? registry
                                : (a == "--package")  ? package
                                                      : scope;
            into = argv[++i];
            if (!require_value(a, into)) return 1;
        } else if (a == "--dev") {
            // --dev IS --scope dev.
            dev_flag = true;
        } else if (a.rfind("--git=", 0) == 0) {
            git_url = a.substr(6);
            if (!require_value("--git", git_url)) return 1;
        } else if (a.rfind("--tag=", 0) == 0) {
            tag = a.substr(6);
            if (!require_value("--tag", tag)) return 1;
        } else if (a.rfind("--rev=", 0) == 0) {
            rev = a.substr(6);
            if (!require_value("--rev", rev)) return 1;
        } else if (a.rfind("--path=", 0) == 0) {
            path_dir = a.substr(7);
            if (!require_value("--path", path_dir)) return 1;
        } else if (a.rfind("--registry=", 0) == 0) {
            registry = a.substr(11);
            if (!require_value("--registry", registry)) return 1;
        } else if (a.rfind("--package=", 0) == 0) {
            package = a.substr(10);
            if (!require_value("--package", package)) return 1;
        } else if (a.rfind("--scope=", 0) == 0) {
            scope = a.substr(8);
            if (!require_value("--scope", scope)) return 1;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        } else {
            positional.push_back(a);
        }
    }
    // --dev and --scope name ONE scope — the two together die.
    if (dev_flag && !scope.empty()) {
        std::fputs("vcpm: error: --dev and --scope name ONE scope — --dev IS "
                   "--scope dev\n",
                   stderr);
        return 1;
    }
    if (dev_flag) scope = "dev";
    if (positional.empty()) {
        std::fputs("vcpm: error: 'vcpm add' requires a dependency name "
                   "(vcpm add <name>[@<spec>])\n",
                   stderr);
        return 1;
    }
    if (positional.size() > 2) {
        std::fputs("vcpm: error: 'vcpm add' takes one dependency and at most "
                   "one manifest path\n",
                   stderr);
        return 1;
    }
    const std::string manifest = positional.size() == 2
                                     ? positional[1]
                                     : std::string("vcpm.json");
    // The dep spec: name[@spec] — the FIRST '@' splits (a name cannot contain
    // one; the boundary is the spec's own).
    const std::string dep_arg = positional[0];
    const size_t at = dep_arg.find('@');
    const std::string name = dep_arg.substr(0, at);
    const std::string spec =
        at == std::string::npos ? std::string() : dep_arg.substr(at + 1);
    if (name.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: dependency '%s' has an empty name\n",
                     dep_arg.c_str());
        return 1;
    }
    if (at != std::string::npos && spec.empty()) {
        std::fprintf(stderr,
                     "vcpm: error: dependency '%s' has an empty version spec\n",
                     dep_arg.c_str());
        return 1;
    }

    // THE SOURCE LAW's CLI adjudication — the schema's own combination laws,
    // enforced BEFORE any write (a contradiction dies here, not in the
    // manifest).
    if (!git_url.empty() && !path_dir.empty()) {
        std::fputs("vcpm: error: --git and --path name ONE source — a dep "
                   "cannot have both\n",
                   stderr);
        return 1;
    }
    // The ONE-source law extends to the registry channel.
    if (!registry.empty() && (!git_url.empty() || !path_dir.empty())) {
        std::fputs("vcpm: error: --registry and --git/--path name ONE source "
                   "— a dep cannot have both\n",
                   stderr);
        return 1;
    }
    if (!package.empty() && registry.empty()) {
        std::fputs("vcpm: error: --package requires --registry (the \"package\" "
                   "field names a package IN a declared registry)\n",
                   stderr);
        return 1;
    }
    if (!registry.empty() && package.empty()) {
        std::fputs("vcpm: error: --registry requires --package (a registry "
                   "source names what to fetch)\n",
                   stderr);
        return 1;
    }
    if ((!tag.empty() || !rev.empty()) && git_url.empty()) {
        std::fputs("vcpm: error: --tag/--rev require --git\n", stderr);
        return 1;
    }
    if (!tag.empty() && !rev.empty()) {
        std::fputs("vcpm: error: \"tag\" and \"rev\" are contradictory pins — "
                   "one source, one pin\n",
                   stderr);
        return 1;
    }
    if (!spec.empty() &&
        (!git_url.empty() || !path_dir.empty() || !registry.empty())) {
        std::fprintf(stderr,
                     "vcpm: error: '%s' — a version spec belongs to the vcpkg "
                     "channel; --git/--path/--registry deps are pinned, not "
                     "spec'd\n",
                     dep_arg.c_str());
        return 1;
    }

    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string original = ss.str();
    const auto vr = vcpm::manifest::validate(original, manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const auto& model = vr.manifest;

    if (model.deps.count(name)) {
        std::fprintf(stderr,
                     "vcpm: error: dep \"%s\" is already declared\n",
                     name.c_str());
        return 1;
    }

    // The registry must be DECLARED (the root-level law — a dep references
    // the registry table, it does not fabricate it). An undeclared registry
    // dies HERE with a clear message, before any mutation — not as the
    // self-check's internal error.
    if (!registry.empty() && !model.registries.count(registry)) {
        std::fprintf(stderr,
                     "vcpm: error: registry \"%s\" is not declared (declare "
                     "it in the top-level \"registries\" block)\n",
                     registry.c_str());
        return 1;
    }

    // THE PRE-CHECK: the policy evaluates the NEW dep's evidence before any
    // byte lands — the SAME channels (installed port / native package /
    // honest NOASSERTION) and the SAME failure modes as the gate.
    std::error_code ec;
    const fs::path manifest_abs = fs::absolute(manifest, ec);
    const fs::path root =
        ec ? fs::path(manifest).parent_path() : manifest_abs.parent_path();
    const std::string root_s = root.empty() ? std::string(".") : root.string();
    const fs::path deps_dir = fs::path(root_s) / ".dependencies";

    vcpm::licenses::evidence ev;
    ev.license = "NOASSERTION";
    ev.source = "none";
    if (!git_url.empty()) {
        // The git channel: the clone at .dependencies/vcpm/<name> (when one
        // exists — a fresh add has no clone, and NOASSERTION is honest).
        ev = vcpm::licenses::from_native_package(deps_dir / "vcpm" / name,
                                                 name);
    } else if (!path_dir.empty()) {
        // The native (path) channel: the package's own vcpm.json / LICENSE.
        ev = vcpm::licenses::from_native_package(fs::path(root_s) / path_dir,
                                                 name);
    } else if (!registry.empty()) {
        // The registry channel has NO installed evidence at add time — the
        // honest NOASSERTION stands (the pre-check's lenient/strict law rides
        // on it).
    } else {
        // The vcpkg channel: the installed port's SPDX conclusion (when one
        // exists — exactly one triplet, the same rule as the SBOM CLI).
        const auto triplets = scan_triplets((deps_dir / "installed").string());
        if (triplets.size() == 1)
            ev = vcpm::licenses::from_installed_vcpkg_port(deps_dir,
                                                           triplets[0], name);
    }
    {
        // The pre-check's graph is the MINIMAL provenance — the root and the
        // dep being added (no transitive closure; `add` declares a single
        // dep, and its pre-check judges THAT dep's license).
        prov_graph graph;
        graph.root = model.name;
        prov_node root_node;
        root_node.deps.push_back(name);
        graph.nodes[model.name] = root_node;
        prov_node n;
        n.license = ev.license;
        n.scope = scope; // the exemption reaches the pre-check
        graph.nodes[name] = n;
        const std::string violation = license_policy_violation(graph, model);
        if (!violation.empty()) {
            std::fprintf(stderr,
                         "vcpm: error: license policy violation: %s\n",
                         violation.c_str());
            return 1;
        }
    }

    // Mutate, then THE SELF-CHECK: the mutated text must re-parse,
    // re-validate, AND carry the new dep. A mutation that breaks the schema
    // (or lands the member nowhere) dies HERE — zero disk mutation.
    new_dep dep;
    dep.name = name;
    dep.spec = spec;
    dep.git = git_url;
    dep.pin = !tag.empty() ? tag : rev;
    dep.pin_is_tag = !tag.empty();
    dep.path = path_dir;
    dep.registry = registry;
    dep.package = package;
    dep.scope = scope;

    std::string mutated;
    std::string err;
    if (!mutate_manifest_add(original, dep, mutated, err)) {
        std::fprintf(stderr, "vcpm: error: %s\n", err.c_str());
        return 1;
    }
    const auto vr2 = vcpm::manifest::validate(mutated, manifest);
    if (!vr2.ok || !vr2.manifest.deps.count(name)) {
        std::fputs("vcpm: error: internal: the mutation did not produce a "
                   "valid manifest carrying the new dep — nothing written\n",
                   stderr);
        if (!vr2.ok) print_diagnostics(manifest, vr2.errors);
        return 1;
    }

    std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "vcpm: error: cannot write '%s'\n",
                     manifest.c_str());
        return 1;
    }
    out << mutated;
    if (!out) {
        std::fprintf(stderr, "vcpm: error: write failed for '%s'\n",
                     manifest.c_str());
        return 1;
    }

    // The success rides the dep's own words.
    std::string desc = name;
    if (!git_url.empty()) {
        desc += " from git " + git_url;
        if (!tag.empty())
            desc += " (tag " + tag + ")";
        else if (!rev.empty())
            desc += " (rev " + rev + ")";
    } else if (!path_dir.empty()) {
        desc += " from path " + path_dir;
    } else if (!registry.empty()) {
        desc += " from registry " + registry + " (package " + package + ")";
    } else if (!spec.empty()) {
        desc += "@" + spec;
    }
    if (!scope.empty())
        desc += " (scope " + scope + ")";
    std::printf("vcpm: added %s to %s\n", desc.c_str(), manifest.c_str());
    return 0;
}

// `vcpm remove <name> [vcpm.json]` — THE DEPENDENCY MUTATOR'S TWIN.
//
// THE SELF-CHECK: the mutated text must re-parse, re-validate, AND no longer
// carry the dep — or nothing is written. THE LOCK IS INSTALL'S JURISDICTION:
// a stale pin for a removed dep dies at the next install (which regenerates
// the lock from the manifest) — add's twin law.
int cmd_remove(int argc, char** argv) {
    std::vector<std::string> positional;
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%.*s'\n",
                         static_cast<int>(a.size()), a.data());
            return 1;
        }
        positional.push_back(a);
    }
    if (positional.empty()) {
        std::fputs("vcpm: error: 'vcpm remove' requires a dependency name "
                   "(vcpm remove <name>)\n",
                   stderr);
        return 1;
    }
    if (positional.size() > 2) {
        std::fputs("vcpm: error: 'vcpm remove' takes one dependency and at "
                   "most one manifest path\n",
                   stderr);
        return 1;
    }
    const std::string name = positional[0];
    if (name.empty()) {
        std::fputs("vcpm: error: 'vcpm remove' requires a non-empty "
                   "dependency name\n",
                   stderr);
        return 1;
    }
    const std::string manifest = positional.size() == 2
                                     ? positional[1]
                                     : std::string("vcpm.json");

    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "%s: error: cannot open manifest\n",
                     manifest.c_str());
        return 1;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string original = ss.str();
    const auto vr = vcpm::manifest::validate(original, manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const auto& model = vr.manifest;

    if (!model.deps.count(name)) {
        std::fprintf(stderr, "vcpm: error: dep \"%s\" is not declared\n",
                     name.c_str());
        return 1;
    }

    std::string mutated;
    std::string err;
    if (!mutate_manifest_remove(original, name, mutated, err)) {
        std::fprintf(stderr, "vcpm: error: %s\n", err.c_str());
        return 1;
    }
    // THE SELF-CHECK: the mutated text must re-parse, re-validate, AND no
    // longer carry the dep. A mutation that breaks the schema (or leaves the
    // dep behind) dies HERE — zero disk mutation.
    const auto vr2 = vcpm::manifest::validate(mutated, manifest);
    if (!vr2.ok || vr2.manifest.deps.count(name)) {
        std::fputs("vcpm: error: internal: the mutation did not produce a "
                   "valid manifest without the dep — nothing written\n",
                   stderr);
        if (!vr2.ok) print_diagnostics(manifest, vr2.errors);
        return 1;
    }

    std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "vcpm: error: cannot write '%s'\n",
                     manifest.c_str());
        return 1;
    }
    out << mutated;
    if (!out) {
        std::fprintf(stderr, "vcpm: error: write failed for '%s'\n",
                     manifest.c_str());
        return 1;
    }

    std::printf("vcpm: removed %s from %s\n", name.c_str(),
                manifest.c_str());
    return 0;
}

} // namespace vcpm::cli