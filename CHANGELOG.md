# Changelog

All notable changes to vcpm, documented for users. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project
adheres to [Semantic Versioning](https://semver.org/).

## 0.16.3 — current

### Added

- **`${triplet}` include-path variable**: a manifest writes
  `.dependencies/installed/${triplet}/include/...` and the build resolves
  `${triplet}` to the one installed triplet directory — the same value the
  libs-form `-I` synthesis rides, so the two never drift. Honest death: no
  triplet (deps not installed) or more than one (ambiguous) is named, never
  guessed. A manifest that never writes `${triplet}` is a no-op.

### Fixed

- **the permissive-lock note told the truth**: `resolved permissively: no
  probeable registry` fired even when the lock pins HAD been written into
  the generated manifest (baseline probeable). The counter now moves only
  when a locked dep actually rode bare.

## 0.16.2

### Added

- **`frameworks` when-block channel**: Apple framework names fold into a
  target's link layer — `-framework <name>` on the link/solink edges,
  outermost after `systemLibs` (the order law). An msvc target carrying
  them dies at generation with a named diagnostic: frameworks are an
  Apple-platform link concept, msvc has no equivalent.

## 0.16.1

### Fixed

- **nasm `.inc` freshness**: editing an `%include`'d `.inc` now triggers
  reassembly. nasm's `-MD` depfile names the main file alone — the
  includes were invisible to it — so the nasm edge now declares its
  source's sibling `.inc` files as regular inputs. Before this, a `.inc`
  edit left the edge clean and the binary stale.

## 0.16.0

### Changed

- **Plugins live in their own repos**: the bundled GLSL plugin is gone —
  `vcpm-plugin-glsl`, and every plugin, is an independent repository you
  install onto your `PATH` (a bare `"glsl"` entry resolves there; the
  ecosystem law: each plugin owns its constraints — its build, its CI,
  its releases). vcpm keeps the MECHANISM — the wire protocol, the
  `plugins` declaration, the discovery laws — and the mechanism is
  untouched. `make install` now ships exactly one binary: `vcpm`.

## 0.15.72

### Added

- **The Mach-O shared-lib channel (V2.5)**: vcpm builds, links, and
  diagnoses native macOS shared libraries in ld64's own vocabulary. The ABI
  identity rides `-Wl,-install_name,@rpath/<soname>` (ELF keeps
  `-Wl,-soname`), rpath is `@loader_path` (ELF keeps `$ORIGIN`), and the
  exports allowlist emits an exported-symbols list consumed by
  `-Wl,-exported_symbols_list` (ELF keeps the version script). The SONAME
  ABI check reads its evidence through otool on Mach-O hosts
  (install_name / LC_LOAD_DYLIB) and through readelf on ELF. `.so` naming
  stays on macOS — dyld ignores the extension, and the symlink chain stages
  identically.

### Fixed

- **tar.zst packaging is honest on every host**: the archive is written
  in-process — a ustar writer with the reproducibility law baked in (sorted
  members, mtime 0, ownership 0:0) — and zstd runs as its own checked
  command. The old `tar | zstd` pipeline hid tar's death behind zstd's zero
  and announced a 13-byte empty archive as a success.
- **The eternal relink on Apple toolchains**: ld64's `-Wl,-t` trace lists
  archive MEMBERS (`libfoo.a(bar.o)`), not real paths, and ninja held every
  link edge dirty forever. The apple trace dialect folds members back to
  their archive and dedupes — the depfile names real files only, and
  rebuilds converge to "no work to do".
- **The test suite speaks the host's own words**: fixtures ride the host's
  os word (uname's answer) instead of a hardcoded "linux"; tmp roots
  canonicalize (/tmp vs /private/tmp); probe expectations (epoll, modules,
  clang-tidy) are measured per platform and skip honestly when a capability
  is absent; the pty oracle rides the BSD `script` dialect; the avif chain
  rides hermetic stub tools — the suite never assumes a host tool git
  cannot track.

## 0.15.71

### Added

- **The AppImage export (V2.4)**: `vcpm package --format appimage` stages a
  self-contained AppDir — your app in `usr/bin`, your project's shared
  libraries bundled in `usr/lib`, an `AppRun` launcher, a desktop entry, and
  `.DirIcon` when the project ships one. The app runs from the AppDir without
  the source tree. If `appimagetool` is installed, vcpm finalizes a
  `.AppImage`; otherwise it keeps the plain AppDir and prints how to run it.

## 0.15.70

### Changed

- **The exact PM install suggestion (V2.3-R2)**: when a system prerequisite
  is missing, vcpm now prints the EXACT, copy-pasteable install command for
  the detected package manager — `sudo pacman -S …`, `sudo apt install …`,
  `sudo dnf install …`, `brew install …`, `winget install …` — instead of a
  bare package list. Suggest-only, per the PM law: the query side is
  elevation-free and vcpm runs it freely; the install side needs root, so
  vcpm only suggests, never executes. An unrecognized manager degrades to an
  honest empty string — never a fabricated command.

## 0.15.69

### Added

- **The channel policy (V2.3-R1)**: which channel resolves each string-spec
  dependency — the vcpkg channel, or the host's system channel. The reserved
  `resolution` section in `.vcpmrc` holds the per-dep and global policy
  (closed domain: `ask`, `vcpkg`, `system`); the per-dep entry wins over the
  global default, and with neither declared the system-first default applies.
  The `ask` policy prompts on a TTY (system or vcpkg?) and falls back per
  config on a non-TTY — it never blocks in CI. `--use-vcpkg` forces the vcpkg
  channel for every string-spec dep, bypassing the system-first filter with
  zero prompts: the CI/docker escape hatch, mutually exclusive with
  `--system-deps`. Install, the doctor provenance report, and the lock
  hygiene all consult the one decision. The config loader skips the reserved
  `resolution` key yet preserves it on persistence — a prompted `vcpm config`
  run never clobbers your channel policy.

## 0.15.68

### Added

- **The SONAME ABI check (V2.2)**: after a successful build, vcpm compares
  what each consumer binary ACTUALLY links (its `NEEDED` entries, read from
  the binary with `readelf -d`) against the SONAME each versioned library
  ACTUALLY carries (read from the `.so`). A stale ABI link — a consumer whose
  `NEEDED` soname disagrees with the library's current one (`NEEDED
  libfoo.so.1`, but the lib now carries `libfoo.so.2`) — warns BY NAME,
  naming both sonames. Evidence over declaration: both sides are read from
  the binaries, so the `soname` override rides automatically. The check is a
  diagnosis on top of the product — warnings only, never fatal; probe-gated
  (no `readelf`, a non-ELF host, skips honestly); a project with no
  versioned lib stays fast and silent.

## 0.15.67

### Added

- **The `.pc` → package bridge (V2.2-R2)**: the system channel's provenance
  line names the PROVIDING package — the dep's `.pc` is discovered through
  the host's own pkg-config (`pcfiledir`), and the host package manager's
  file-owner query (`pacman -Qo` / `dpkg -S` / `rpm -qf --qf %{NAME}`) names
  the provider: `zlib: system 1.3.1.zlib-ng (provided by zlib-ng-compat)`.
  Elevation-free and total: an unowned file, a cold files db, or a manager
  without a file-owner query degrades to an honest `(provider unknown)` —
  never a silent empty, never a fabricated provider.

## 0.15.66

### Added

- **Per-dep provenance report (V2.2-R1)**: `vcpm doctor` now reports how
  every declared dep resolves — `zlib: system 1.3.1` (the host's own
  pkg-config version), `tinyxml2: vcpkg 11.0.0` (the lock's version), or
  the `path`/`git`/`prebuilt`/`sdk`/`registry` channel names. The system
  branch mirrors the system-first filter exactly (one channel, never
  two); versions ride evidence (the host probe and the lock), and an
  absent version degrades honestly (`(unpinned)`), never fabricated. The
  install-time system-first note carries the version too.

## 0.15.65

### Fixed

- **Lockfile hygiene**: a dep the host's pkg-config resolves (the
  system-first channel) is never pinned in `vcpm.lock`, even when vcpkg's
  status file knows it from a past install. The lockfile writer now mirrors
  the generated-manifest writer's system-first filter exactly — one channel,
  two writers, never drift. The lock records the resolution history, and a
  system-first dep resolved through the system channel, so pinning it would
  claim a vcpkg provenance that never happened.

## 0.15.64

### Added

- **Versioned shared libraries (`sharedVersion`, `soname`)**: a lib target
  may declare `"sharedVersion": "X.Y.Z"` (three dot-separated integers) and
  an optional `"soname"` ABI-number override. The emitter then produces the
  real `lib<name>.so.X.Y.Z`, sets the SONAME `lib<name>.so.N` via
  `-Wl,-soname` (N = the override, else the major), and lays the
  `lib<name>.so.N` + `lib<name>.so` symlinks with relative (relocatable)
  targets. Prefix staging carries the symlinks byte-for-byte and the
  receipt verifies them on uninstall. An undeclared `sharedVersion` leaves
  the historic `.so` law untouched. New suite: `tests/test_soname.cpp`.

## 0.15.63

### Added

- **Per-target source-language override (`lang`)**: a target may declare
  `"lang": "cxx"` to compile its `.c` sources through the C++ channel, so
  they carry C++ linkage (mangled symbols, exception unwinding) — the
  `set_source_files_properties(... LANGUAGE CXX)` equivalent. Routing stays
  extension-based by default; the override is declared, never inferred.
  Required to build projects that vendor a C library they deliberately
  compile as C++ (aseprite's lua).

## 0.15.62

### Added

- **System-first resolution** (the first piece of the packaging &
  ownership era): a string dep the host's own pkg-config resolves is no
  longer asked of vcpkg — it rides the pkg-config channel only, with an
  honest note. libs-form and features deps are exempt (vcpkg-channel
  concepts a host `.pc` cannot express).

## 0.15.61

### Added

- **The generated-source law**: a compile target may name a custom
  target's literal output as a source. The file need not exist at
  generation time (clean checkout); ninja wires it as a regular input
  edge — ordering AND freshness from one edge, the depfile law intact.

## 0.15.60

### Added

- **Lib→lib deps**: the transitive closure (`dep_closure`, BFS discovery
  + Kahn topological order) rides both the compile edge (transitive
  PUBLIC includes) and the link edges (archive order, dependents first).
  The lib graph must be acyclic — a cycle dies at generation with a name.
- **Path-dep merge**: a dep's configure probes, public include dirs, and
  global defines ride its lowered targets, so header-only and
  macro-gated deps compose.

## 0.15.59

The version this changelog starts with; earlier development history
predates it. The feature set below is what this release carries.

### Project definition

- One declarative `vcpm.json`: app, lib, test, and custom targets, plus
  plugin-declared target types.
- Platform-conditional `when` blocks: os/arch/triple predicates (AND
  across kinds, OR within a list) merging src, defines, deps, systemLibs,
  asmFlags, and exports. Conditions are data, not control flow.
- `exports` with linker-symbol validation: GNU version scripts, Apple
  exported-symbols lists, and MSVC module definitions. Injected names are
  rejected at parse.
- `after` for target ordering (order-only, so outputs never become compile
  inputs); `pch`, `unity`, and C++20 `modules` as per-target build shapes.
- Assembly channels: GAS (`.s`, `.S`) and NASM (`.asm`), with `asmFlags`
  and `nasmFormat` overrides; format inferred from the active triple.
- `std`, `warnings`, `optimize`, `profile` (debug/release/relwithdebinfo/
  size), and `defines`: you declare the meaning and vcpm emits the right
  flags, so the same manifest works on GCC, Clang, and MSVC.

### Dependencies

- Five sources: vcpkg (npm-style version comparators resolved against a
  probeable registry, degrading gracefully without one), path (sibling
  projects, with a CMake bridge for legacy trees), git (tag/rev-pinned,
  npm-style pin precedence, lock-file wins), private registries (vcpm-git
  and vcpkg kinds), and prebuilt binaries (URL templates, mandatory SHA-256
  digests, archives deleted on tamper, zip-slip defense).
- The SDK channel: vendor SDK locators referenced from deps by name, fed
  by the config channel, with pkg-config fallback.
- `systemDependencies` with capability probing, package-manager detection,
  and install suggestions; vcpm reports, and you run the install.
- `vcpm.lock`: deterministic, sorted, timestamp-free; resolved versions,
  git revisions, prebuilt digests. Failed installs never touch it.
- Project-local binary cache; host-capability probe cache; offline mode
  with `--vendor-dir` pairing.

### Build & test

- Deterministic generated Ninja builds in `.build/`, never hand-written;
  same input, same bytes.
- `vcpm build`, `vcpm run [name]`, `vcpm test [file|pattern]` with
  40-line log tails.
- Configure probes: feature detection measured against the active
  toolchain, verdicts in a generated header. A failed measurement is a
  verdict, not a build failure.
- Cross-compilation: `--target <triple|toolchain-json>` (four builtin
  triples), `.build/<triple>/` layouts, vcpkg triplet mapping, emulator
  routing for tests, and `[SKIPPED]` reporting when there is no emulator.
- `vcpm doctor`: the host-prerequisite report, CI-gateable.
- `vcpm compdb`: compile_commands.json (and `--link`), the LSP contract.

### Plugins & custom steps

- A closed wire protocol (api_version 1) for build plugins: open target
  config, closed response schema, no CR/LF on the wire.
- `vcpm-plugin-glsl` (GLSL → SPIR-V) ships with vcpm.
- Custom targets: `cmd`/`inputs`/`outputs` with `{{in}}`/`{{out}}`/
  `{{stem}}` templates, for shader compilation, codegen, and asset
  transforms.

### Editor & IDE integration

- `vcpm export <vs2022|xcode> --out <dir>`: deterministic export IR plus
  runtime-resolved template bundles. If templates are missing, it fails and
  names every location searched rather than silently producing an IR-only
  export.

### Shipping

- `vcpm install --prefix`: staged installs with per-file SHA-256 receipts,
  `.pc` exports for every lib target, and `--dry-run`.
- `vcpm package`: tar.zst (byte-identical across runs) or zip release
  archives, receipt-verified before bundling.
- `vcpm uninstall`: removes only what the receipt proves, hash-verified;
  tampered files are kept.
- `vcpm sbom`: CycloneDX/SPDX emission; a license is included only when a
  source states it. `--check-licenses` runs the copyleft gate with
  provenance chains.

### Quality of life

- `vcpm init` scaffolds a buildable project: manifest, source, smoke test,
  editor config, and a `.gitignore` covering the generated directories
  (appended once).
- `vcpm config`: machine-local settings resolved into `.vcpmrc`;
  environment variables take precedence, prompts only appear on a TTY,
  paths are validated before saving, and it never blocks in CI.
- `vcpm add`/`remove`: manifest rewrites that preserve formatting and key
  order; the license policy pre-checks before anything is written.
- A total JSON parser: `file:line:col` diagnostics, every violation
  reported immediately.
- Closed schemas everywhere: unknown members are rejected at parse, naming
  the offender.
- `vcpm colors`: the easter egg.