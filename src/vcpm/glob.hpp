// src/vcpm/glob.hpp — THE glob law: one implementation, shared by the vcpm
// core and external plugins (vcpm-plugin-glsl vendors this header — the
// wire protocol is the contract; the header is a convenience, vendored
// with its provenance).
//
// WHY ONE HOME: pattern semantics that diverge between the core and a plugin
// are a bug factory. The law, pinned by the suites:
//   - Magic characters per segment: * ? [...]  (fnmatch, FNM_PATHNAME — *
//     never eats a slash, so a pattern matches one directory level per star)
//   - A segment that is EXACTLY `**` is a globstar — zero or more
//     directory levels (the bash/git/npm convention). Everything else is
//     unchanged: one level per star, lexicographic, deduped.
//   - Expansion is lexicographic and deduped, so generation is byte-deterministic
//   - Generation-time expansion (the zero-boilerplate law): adding a source
//     file requires zero manifest edits; `vcpm build` regenerates and ninja knows
//
// glob_expand returns the ROOT-RELATIVE generic-string matches, sorted and
// deduped. It does NOT enforce the zero-match law — that verdict belongs to the
// caller (the core reports "no input files match"; a plugin dies naming the
// pattern). A pattern matching nothing is an error, never a silent empty.

#pragma once

#include <fnmatch.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace vcpm::glob {

namespace fs = std::filesystem;

inline bool has_magic(const std::string& segment) {
    return segment.find_first_of("*?[") != std::string::npos;
}

inline std::vector<std::string> split_pattern(const std::string& pattern) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= pattern.size()) {
        size_t slash = pattern.find('/', start);
        size_t end = (slash == std::string::npos) ? pattern.size() : slash;
        if (end > start) segments.push_back(pattern.substr(start, end - start));
        start = end + 1;
    }
    return segments;
}

inline std::vector<std::string> glob_expand(const fs::path& root,
                                            const std::string& pattern) {
    const auto segments = split_pattern(pattern);
    std::vector<fs::path> frontier{root};
    std::error_code ec;
    for (size_t si = 0; si < segments.size(); ++si) {
        const bool last = si + 1 == segments.size();
        std::vector<fs::path> next;
        if (!has_magic(segments[si])) {
            for (const auto& dir : frontier) {
                fs::path candidate = dir / segments[si];
                if (last) {
                    if (fs::is_regular_file(candidate, ec)) next.push_back(candidate);
                } else if (fs::is_directory(candidate, ec)) {
                    next.push_back(candidate);
                }
            }
        } else if (segments[si] == "**") {
            // Globstar (the law): a segment that is EXACTLY `**` spans
            // zero or more directory levels — the bash-globstar / git / npm
            // convention. A lone `*` still eats exactly one level
            // (FNM_PATHNAME); `**` exists precisely to eat the slashes.
            for (const auto& dir : frontier) {
                if (last) {
                    // `**` as the last segment: every regular file at any
                    // depth below the frontier (the last-segment-is-a-file
                    // law still holds).
                    for (fs::recursive_directory_iterator it(dir, ec), end;
                         it != end; it.increment(ec)) {
                        if (it->is_regular_file(ec)) next.push_back(it->path());
                    }
                } else {
                    // Zero levels: the frontier dir itself joins the
                    // frontier, so the NEXT segment can match its direct
                    // children — that is what `data/**/*.md` means.
                    next.push_back(dir);
                    for (fs::recursive_directory_iterator it(dir, ec), end;
                         it != end; it.increment(ec)) {
                        if (it->is_directory(ec)) next.push_back(it->path());
                    }
                }
            }
        } else {
            for (const auto& dir : frontier) {
                if (!fs::is_directory(dir, ec)) continue;
                for (fs::directory_iterator it(dir, ec), end; it != end;
                     it.increment(ec)) {
                    const std::string name = it->path().filename().string();
                    if (fnmatch(segments[si].c_str(), name.c_str(),
                                FNM_PATHNAME) != 0)
                        continue;
                    if (last) {
                        if (fs::is_regular_file(it->path(), ec))
                            next.push_back(it->path());
                    } else if (fs::is_directory(it->path(), ec)) {
                        next.push_back(it->path());
                    }
                }
            }
        }
        frontier = std::move(next);
    }
    std::vector<std::string> matches;
    for (auto& p : frontier)
        matches.push_back(fs::relative(p, root).generic_string());
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

} // namespace vcpm::glob