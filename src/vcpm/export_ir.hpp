// src/vcpm/export_ir.hpp — V20-R1: THE CANONICAL EXPORT IR.
//
// `vcpm export <ide> --out <dir>` lowers the RESOLVED graph (V13 merges,
// V14 when-fold, the platform identity — the same pipeline `build` rides,
// via main.cpp's generate_project) into a deterministic JSON document at
// <dir>/export-ir.json. The IR is the contract: the template engine
// (a later rung) renders native IDE bundles from it with ZERO recursion —
// the folder tree arrives PRE-COMPUTED (childFolderIds / childFileIds), so
// a template walks a flat list instead of nesting.
//
// THE DETERMINISM LAW (the spec's own word): every GUID is a UUIDv5
// (RFC 4122 §4.3: SHA-1 over the DNS namespace UUID + a scoped name,
// version/variant bits set); every xcodeId is the first 24 hex chars of
// SHA-256 over the scoped path. Two runs are BYTE-IDENTICAL — pinned in
// tests/test_v20_export.cpp.
//
// SCOPE OF R1: the built-in compile channels (app/lib/test). Custom
// targets (customCommands), plugin targets, and the ext-dep flag lowering
// (libDirs/libs — pkg-config's flags are a STRING channel; parsing them
// would be filename archaeology, the V3 law's forbidden class) are
// ledgered-not-built.
#pragma once

#include "glob.hpp"
#include "manifest.hpp"
#include "sha1.hpp"
#include "sha256.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace vcpm::export_ir {

namespace fs = std::filesystem;

// The RFC 4122 DNS namespace UUID — the standard seed for UUIDv5. A
// constant, not folklore: 6ba7b810-9dad-11d1-80b4-00c04fd430c8.
inline const std::uint8_t* dns_namespace() {
    static const std::uint8_t ns[16] = {0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad,
                                        0x11, 0xd1, 0x80, 0xb4, 0x00, 0xc0,
                                        0x4f, 0xd4, 0x30, 0xc8};
    return ns;
}

// UUIDv5 (RFC 4122 §4.3): SHA-1(namespace || name), then the version
// nibble (0101) and the variant bits (10xx) are SET — the bits, not the
// hope (the test pins both nibbles).
inline std::string uuid5(const std::string& name) {
    const std::uint8_t* ns = dns_namespace();
    std::string input(reinterpret_cast<const char*>(ns), 16);
    input += name;
    const std::string digest = sha1::hex(input); // 40 hex chars = 20 bytes
    auto nib = [](char c) -> std::uint8_t {
        return static_cast<std::uint8_t>(
            c <= '9' ? c - '0' : ((c | 0x20) - 'a' + 10));
    };
    std::uint8_t b[20];
    for (int i = 0; i < 20; ++i)
        b[i] = (nib(digest[2 * i]) << 4) | nib(digest[2 * i + 1]);
    b[6] = (b[6] & 0x0f) | 0x50; // version 5
    b[8] = (b[8] & 0x3f) | 0x80; // RFC 4122 variant
    // The UUID consumes the FIRST 16 digest bytes (SHA-1 is 20; the extra
    // four are padding's business, not the UUID's).
    char out[37];
    std::snprintf(out, sizeof out,
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
                  "%02x%02x%02x%02x%02x%02x",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8],
                  b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return std::string(out, 36);
}

// The 96-bit xcodeId: the first 24 hex chars of SHA-256 over the scoped
// input (the spec's "96-bit SHA-256 hex"). Deterministic, and stable
// across runs — regenerating IDE files never dirties Git diffs.
inline std::string xcode_id(const std::string& scoped) {
    return sha256::hex(scoped).substr(0, 24);
}

// THE SOURCE GROUPING — the extension picks the group (the emitter's
// channel law, one octave over): cxx (.cpp/.cxx/.cc/.c++), cc (.c), asm
// (.s/.S/.asm — the V19 channels), headers (.h/.hpp/.hh/.hxx). An unknown
// extension lands in NO group — the honest gap (R1), never a fabricated
// one. Empty return = ungrouped.
inline std::string source_group(const std::string& path) {
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot == 0) return "";
    const std::string ext = path.substr(dot);
    if (ext == ".cpp" || ext == ".cxx" || ext == ".cc" || ext == ".c++")
        return "cxx";
    if (ext == ".c") return "cc";
    if (ext == ".s" || ext == ".S" || ext == ".asm") return "asm";
    if (ext == ".h" || ext == ".hpp" || ext == ".hh" || ext == ".hxx")
        return "headers";
    return "";
}

// The platform's OWN words for the project block (main.cpp's platform_id,
// mirrored as a value type — the header owns no probe logic).
struct platform_view {
    std::string os;
    std::string arch;
    std::string triple;
};

// A target's expanded source sets (sorted + deduplicated — two globs
// matching the same file yield ONE entry, the determinism law).
struct source_sets {
    std::set<std::string> cxx;
    std::set<std::string> cc;
    std::set<std::string> asm_files;
    std::set<std::string> headers;
};

inline source_sets expand_sources(const fs::path& root,
                                  const std::vector<std::string>& globs) {
    source_sets s;
    for (const auto& glob : globs) {
        for (const auto& f : glob::glob_expand(root, glob)) {
            const std::string group = source_group(f);
            if (group == "cxx") s.cxx.insert(f);
            else if (group == "cc") s.cc.insert(f);
            else if (group == "asm") s.asm_files.insert(f);
            else if (group == "headers") s.headers.insert(f);
        }
    }
    return s;
}

inline nlohmann::json to_json_array(const std::set<std::string>& s) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& v : s) arr.push_back(v); // std::set: already sorted
    return arr;
}

// THE FOLDER TREE — pre-computed so templates render .vcxproj.filters and
// nested PBXGroup hierarchies LINEARLY (the spec's "zero template
// recursion"). Every ancestor of every source file is a node; parentId is
// the parent folder's UUIDv5 ("" at top level); children are id lists
// sorted by path. A top-level file (no directory) creates NO folder —
// there is nothing to nest under.
struct folder_node {
    std::set<std::string> child_folders; // paths
    std::set<std::string> child_files;   // paths
};

inline void add_folder_chain(std::map<std::string, folder_node>& folders,
                             const std::string& file) {
    // Ancestors of "src/mathlib/add.cpp": "src", then "src/mathlib".
    size_t pos = 0;
    while (true) {
        const size_t slash = file.find('/', pos);
        if (slash == std::string::npos) break;
        folders[file.substr(0, slash)]; // touch: default-constructs
        pos = slash + 1;
    }
    const size_t slash = file.rfind('/');
    if (slash == std::string::npos) return; // top-level file: no folder
    folders[file.substr(0, slash)].child_files.insert(file);
}

inline nlohmann::json lower(const manifest::model& m, const fs::path& root,
                            const platform_view& plat) {
    nlohmann::json doc;

    // --- project ----------------------------------------------------------
    nlohmann::json project;
    project["name"] = m.name;
    project["version"] = m.version;
    project["triple"] = plat.triple;
    project["os"] = plat.os;
    project["arch"] = plat.arch;
    project["guid"] = uuid5("project:" + m.name);
    doc["project"] = project;

    // --- targets (sorted by name — the model's own order) ------------------
    std::map<std::string, folder_node> folders;
    nlohmann::json targets = nlohmann::json::array();
    for (const auto& t : m.targets) {
        // R1 scope: the built-in compile channels only (app/lib/test).
        // Custom (customCommands) and plugin targets are ledgered-not-built.
        if (t.type != "app" && t.type != "lib" && t.type != "test") continue;

        nlohmann::json tj;
        tj["name"] = t.name;
        tj["type"] = t.type;
        tj["guid"] = uuid5("target:" + m.name + ":" + t.name);
        tj["xcodeId"] = xcode_id(m.name + ":" + t.name);
        tj["std"] = m.std_value;
        tj["warnings"] = m.warnings;
        tj["optimize"] = m.optimize;
        tj["pch"] = t.pch;
        tj["linkage"] = t.linkage;

        const source_sets sets = expand_sources(root, t.src);
        // Every file of every group feeds the folder tree — the SAME
        // expansion, the SAME truth (no second source of paths).
        for (const auto& f : sets.cxx) add_folder_chain(folders, f);
        for (const auto& f : sets.cc) add_folder_chain(folders, f);
        for (const auto& f : sets.asm_files) add_folder_chain(folders, f);
        for (const auto& f : sets.headers) add_folder_chain(folders, f);

        nlohmann::json sources;
        sources["cxx"] = to_json_array(sets.cxx);
        sources["cc"] = to_json_array(sets.cc);
        sources["asm"] = to_json_array(sets.asm_files);
        sources["headers"] = to_json_array(sets.headers);
        tj["sources"] = sources;

        nlohmann::json defs = nlohmann::json::array();
        for (const auto& d : m.defines) defs.push_back(d);
        for (const auto& d : t.defines) defs.push_back(d);
        tj["defines"] = defs;

        nlohmann::json incs = nlohmann::json::array();
        for (const auto& d : t.include_dirs) incs.push_back(d);
        for (const auto& d : t.public_include_dirs) incs.push_back(d);
        tj["includeDirs"] = incs;

        tj["systemLibs"] = to_json_array(std::set<std::string>(
            t.system_libs.begin(), t.system_libs.end()));
        // V22-R6: the export allowlist rides the IR — the IDE/PRX
        // generators consume the SAME single source of truth the emitter
        // does (sorted + deduped, the determinism law).
        tj["exports"] = to_json_array(std::set<std::string>(
            t.exports.begin(), t.exports.end()));
        tj["projectDeps"] =
            to_json_array(std::set<std::string>(t.deps.begin(), t.deps.end()));
        targets.push_back(tj);
    }
    doc["targets"] = targets;

    // --- folders (sorted by path — the linear render order) -----------------
    nlohmann::json folder_arr = nlohmann::json::array();
    for (const auto& [path, node] : folders) {
        nlohmann::json fj;
        const size_t slash = path.rfind('/');
        const std::string parent_path =
            slash == std::string::npos ? std::string() : path.substr(0, slash);
        fj["path"] = path;
        // parentId is the parent folder's PATH ("" at top level) — the
        // contract the drawn test pins: filters-style templates nest by
        // path; the guid world rides childFolderIds/childFileIds.
        fj["parentId"] = parent_path;
        fj["guid"] = uuid5("folder:" + m.name + ":" + path);
        fj["xcodeId"] = xcode_id(m.name + ":folder:" + path);
        nlohmann::json cf = nlohmann::json::array();
        for (const auto& c : node.child_folders)
            cf.push_back(xcode_id(m.name + ":folder:" + c));
        fj["childFolderIds"] = cf;
        nlohmann::json ff = nlohmann::json::array();
        for (const auto& f : node.child_files)
            ff.push_back(xcode_id(m.name + ":file:" + f));
        fj["childFileIds"] = ff;
        folder_arr.push_back(fj);
    }
    doc["folders"] = folder_arr;

    return doc;
}

} // namespace vcpm::export_ir