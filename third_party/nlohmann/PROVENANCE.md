# Vendored dependency provenance — nlohmann/json

| field          | value                                                        |
|----------------|---------------------------------------------------------------|
| package        | nlohmann/json (MIT)                                           |
| pinned tag     | v3.12.0 (probe: GitHub releases/latest, 2026-12-11)             |
| files          | `single_include/nlohmann/json.hpp` → `json.hpp`               |
|                | `LICENSE.MIT` → `LICENSE.MIT`                                  |
| json.hpp sha256| aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63 |
| LICENSE.MIT sha256 | 46a65cffd1ea955132d95a8dd921640714a8d6b537d2e4e482d31145ae95b603 |
| fetched        | 2026-12-11 from raw.githubusercontent.com/nlohmann/json/v3.12.0/ |

Build note: vcpm compiles this header with `-DJSON_DIAGNOSTIC_POSITIONS=1`
(see the Makefile). That enables public `start_pos()`/`end_pos()` on parsed
values — the position oracle behind `file:line:col` schema diagnostics.
Upgrading the pin is a deliberate event: re-probe the tag, re-hash, update
this file, and let the test suite vouch for the new positions.