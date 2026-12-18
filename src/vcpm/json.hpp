// src/vcpm/json.hpp — vcpm's TOTAL JSON frontend.
//
// The law (AGENTS.md, "Inherited invariants"): the JSON lexer/parser must be
// total — never throws at our API, reports file:line:col: error:, and the CLI
// exits nonzero. xamlc proved the pattern; this is the JSON edition.
//
// Division of labor: nlohmann/json (vendored, MIT, pinned v3.12.0 — see
// third_party/nlohmann/PROVENANCE.md) does the parsing; we do the totality and
// the diagnostics. JSON_DIAGNOSTIC_POSITIONS=1 (set in the Makefile) gives
// parsed values public start_pos()/end_pos() — the position oracle behind the
// line:col schema diagnostics. This header #errors without the define:
// compiler-enforced, not honor-enforced.
#pragma once

#if !defined(JSON_DIAGNOSTIC_POSITIONS) || !(JSON_DIAGNOSTIC_POSITIONS)
#error "vcpm requires -DJSON_DIAGNOSTIC_POSITIONS=1 (see the Makefile)"
#endif

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace vcpm::json {

struct error {
    std::size_t line = 1; // 1-based
    std::size_t col = 1;  // 1-based
    std::string message;
};

struct result {
    bool ok = false;
    nlohmann::json value;      // valid iff ok
    std::vector<error> errors; // empty iff ok — the consistency law
};

namespace detail {

// Maps a 0-based byte offset into text to 1-based line:col. npos or out of
// range degrades to 1:1 — a vaguely located diagnostic still beats a crash
// or silence. O(n) per call; manifests are small and honesty is cheap.
inline void locate(const std::string& text, std::size_t offset,
                   std::size_t& line, std::size_t& col) {
    line = 1;
    col = 1;
    if (offset == std::string::npos) return;
    if (offset > text.size()) offset = text.size();
    std::size_t last_nl = std::string::npos;
    std::size_t newlines = 0;
    for (std::size_t i = 0; i < offset; ++i) {
        if (text[i] == '\n') {
            last_nl = i;
            ++newlines;
        }
    }
    line = newlines + 1;
    col = (last_nl == std::string::npos) ? offset + 1 : offset - last_nl;
}

} // namespace detail

// The one and only way into the JSON value model. Never throws; every input
// yields a consistent result (ok <=> no errors).
inline result parse(std::string_view text, std::string_view origin) {
    (void)origin; // the caller owns the name; the CLI formats file:line:col:
    result r;
    try {
        r.value = nlohmann::json::parse(text);
    } catch (const nlohmann::json::parse_error& e) {
        // nlohmann's parse_error.byte is 1-based ("1 is the index of the first
        // character"); locate() wants a 0-based offset.
        const std::string s(text);
        std::size_t line = 1, col = 1;
        detail::locate(s, e.byte >= 1 ? e.byte - 1 : 0, line, col);
        r.errors.push_back(error{line, col, e.what()});
    } catch (const nlohmann::json::exception& e) {
        r.errors.push_back(error{1, 1, e.what()});
    } catch (...) {
        r.errors.push_back(error{1, 1, "unspecified parse failure"});
    }
    r.ok = r.errors.empty();
    return r;
}

} // namespace vcpm::json