# vcpm

vcpm is a package-aware build orchestrator for C and C++ projects. A single
declarative `vcpm.json` describes your build targets, tests, and custom build
steps; vcpm resolves dependencies through vcpkg, generates Ninja build files,
and wires everything together.

Think of it as npm for C++: one manifest, one command to fetch dependencies,
one command to build.

## Features

- **Declarative project definition** — one `vcpm.json` describes apps,
  libraries, tests, and custom build steps (shader compilation, codegen,
  asset transforms).
- **Dependency resolution** — dependencies are resolved and built through
  vcpkg into `.dependencies/`, then consumed as include and library paths.
  Prebuilt binary dependencies are supported with SHA-256 verification.
- **Generated Ninja builds** — build files are generated from the manifest,
  never hand-written, and are deterministic (same input, same bytes).
- **Precise diagnostics** — a malformed manifest fails at parse time with
  `file:line:col` errors, not at build time.
- **Reproducible lockfiles** — resolved dependency versions, git revisions,
  and prebuilt digests are recorded in `vcpm.lock`.

## Requirements

- A C++20 compiler (GCC 10+, Clang 12+, or MSVC 2019+)
- GNU Make
- [Ninja](https://ninja-build.org/) (the build backend)
- Optional: [vcpkg](https://vcpkg.io/) (dependency resolution), git, curl

## Installation

One line, prebuilt binary (Linux x86_64, macOS arm64), always the newest
`main` build:

```sh
curl -fsSL https://raw.githubusercontent.com/doctor-amaton/vcpm/main/install.sh | sh
```

Or build and install from source:

```sh
git clone https://github.com/doctor-amaton/vcpm.git
cd vcpm
make
sudo make install
```

By default this installs to `/usr/local/bin`. To choose a prefix:

```sh
make install PREFIX=/usr
```

One binary is installed: `vcpm`. Man pages are
installed alongside: `man vcpm` (commands) and `man vcpm.json` (manifest
format). Plugins live in their own repos — `vcpm-plugin-<name>` on your
`PATH` (see [docs/plugins.md](docs/plugins.md)).

## Quick start

```sh
vcpm init --app   # scaffold vcpm.json and a starter source file
vcpm install      # resolve and build dependencies
vcpm build        # generate the Ninja build and compile
vcpm test         # run the test suite
```

## Documentation

- [Getting started](docs/getting-started.md) — your first project, the
  workflow, where things live.
- [The manifest](docs/the-manifest.md) — `vcpm.json` field by field, with
  working examples.
- [CLI reference](docs/cli.md) — every command, grouped by what you're
  trying to do.
- [Dependencies](docs/dependencies.md) — the five sources in depth, the
  channel policy (system-first, the ask, `--use-vcpkg`), the lockfile, the
  caches, offline builds.
- [SDKs](docs/sdks.md) — vendor SDKs the package manager will never carry.
- [System dependencies](docs/system-dependencies.md) — host probing,
  install suggestions, distro mode.
- [Cross-compilation](docs/cross-compilation.md) — the target axis,
  toolchain files, platform conditionals.
- [Build shapes](docs/build-shapes.md) — probes, exports, precompiled
  headers, unity, modules, assembly, ordering, profiles.
- [Plugins](docs/plugins.md) — extending the build with new target types.
- [Editor integration](docs/ides.md) — compile commands and export bundles.
- [Packaging](docs/packaging.md) — staging, receipts, release archives.
- [Licenses](docs/licenses.md) — the SBOM and the copyleft gate.
- [Configuration](docs/config.md) — machine-local settings.

## License

Copyright 2026 Miguel Amaton.

Licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE) for
the full text.