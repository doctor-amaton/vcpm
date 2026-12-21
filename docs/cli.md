# CLI reference

Every vcpm command, grouped by what you're trying to do.

## Getting started

```sh
vcpm init [--app|--lib]
```

Creates a new project in the current directory, named after that directory: a `vcpm.json` with one app target (`--app`, the default) or a library (`--lib`), a `main.cpp`, a smoke test, a `.clangd` config that points the language server at `.build/`, and a `.gitignore` that covers the directories vcpm generates (`.build/` and `.dependencies/`).

If the directory already looks like a project, init stops without overwriting anything. An existing `.gitignore` keeps its contents — vcpm just appends the two lines it needs.

Then:

```sh
vcpm build        # compile everything
vcpm run          # build, then run the start script
vcpm run <name>   # build, then run any script you declared
vcpm test         # build, then run the test script
```

## Testing

- `vcpm test` builds everything and runs the `test` script.
- `vcpm test <file>` runs the tests declared in that manifest.
- `vcpm test <pattern>` runs only the test binaries whose names contain the pattern.

Test output shows the last 40 lines.

## Checking the environment

```sh
vcpm doctor
```

Reports the host prerequisites your dependencies need, and whether they're installed. Exits nonzero if something is missing, so you can use it in CI to gate builds.

## Build and run

- `vcpm build [vcpm.json]` generates the Ninja build files and compiles the project.
- `vcpm run [script]` runs a script from the manifest (defaults to `start`).
- `vcpm test [file|pattern]` runs tests.
- `vcpm compdb` writes `.build/compile_commands.json`, the compilation database editors and tools use for code intelligence. Add `--link` for a symlink at the project root.

## Dependencies

```sh
vcpm install                  # resolve + build dependencies into .dependencies/
vcpm install --prefix <dir>   # stage the product into <dir>
vcpm add <dep>@<spec>         # add a dependency to the manifest
vcpm remove <name>            # remove a dependency from the manifest
```

`install` reads `vcpm.json`, resolves every dependency to an exact version (recorded in `vcpm.lock`), and builds them into `.dependencies/`. Builds are cached, so repeated installs are fast.

`add` and `remove` rewrite the manifest while keeping your formatting and key order intact. Before writing, they check the license policy against the new dependency.

## Shipping

```sh
vcpm install --prefix /usr/local   # stage binaries, libs, headers
vcpm package --format tar.zst      # release archive
vcpm package --format appimage     # self-contained AppDir / AppImage
vcpm uninstall --prefix /usr/local # remove staged files
vcpm sbom                          # generate a bill of materials
```

`install --prefix` copies built artifacts into `<prefix>`: apps into `bin/`, libraries into `lib/`, headers into `include/`. Every file it places is recorded with a SHA-256 receipt, so `vcpm uninstall` removes exactly those files. Every library also gets a pkg-config file.

`vcpm package` produces a release archive as `tar.zst` (byte-identical across runs) or `zip`. It checks the receipt before bundling.

`vcpm package --format appimage` stages a self-contained `AppDir`: your app in `usr/bin`, your project's shared libraries bundled in `usr/lib`, an `AppRun` launcher, and a desktop entry. The app runs from the AppDir without the source tree. If `appimagetool` is installed, vcpm finalizes a `.AppImage`; otherwise it keeps the plain AppDir and tells you how to run it.

`vcpm uninstall` removes only the files the receipt accounts for. If a file has changed since install, it's left alone.

`vcpm sbom` generates a bill of materials in CycloneDX or SPDX format. A license is only listed if the dependency states one. `--check-licenses` runs the copyleft gate.

## Editors and projects

```sh
vcpm export vs2022 --out <dir>
vcpm export xcode --out <dir>
```

Generates a project bundle for Visual Studio 2022 or Xcode. If the templates can't be found, the command fails and lists every location it searched.

## Configuration

```sh
vcpm config                    # interactive setup (TTY only)
vcpm config --check            # show the resolved config and exit
vcpm config --non-interactive  # resolve without prompting, never blocks
```

Saves machine-local settings to `.vcpmrc`. Environment variables take precedence. Prompts only appear on a terminal. Paths are validated before being saved. In CI it never blocks.

## Global flags

| Flag | Meaning |
|------|---------|
| `--target <triple\|path>` | the platform identity for `when` blocks: a builtin triple (`x86_64-w64-mingw32`, `aarch64-linux-gnu`, `wasm32-emscripten`, `aarch64-apple-darwin`) or a toolchain JSON. Env: `VCPM_TARGET`. Cross builds land under `.build/<triple>/`. |
| `--system-deps` | resolve string-spec dependencies against the host's pkg-config instead of vcpkg. `systemDependencies` are probed, and missing ones are reported with install suggestions. vcpm never runs the package manager itself. |
| `--use-vcpkg` | force the vcpkg channel for every string-spec dep: the system-first filter is bypassed (a host-resolvable dep still rides vcpkg) and no prompt fires — the CI/docker escape hatch. Mutually exclusive with `--system-deps`. The per-dep channel policy lives in the `.vcpmrc` `resolution` section (see [Dependencies](dependencies.md)). |
| `--offline` | git and prebuilt dependencies fail without the network. `--vendor-dir <dir>` uses vendored dependencies in place. |
| `--respect-env` | `CC`/`CXX`/`AR` override the tool names, and `CXXFLAGS`/`LDFLAGS` are appended after vcpm's own flags. `VCPM_DISTRO_MODE=1` does the same thing through the environment. |
| `--sanitize <list>` | enable sanitizers. The closed set is `asan`, `ubsan`, `tsan` (comma-separated). |
| `--lto` | enable link-time optimization (`-flto`; GCC/Clang). |
| `--coverage` | enable coverage instrumentation (`--coverage`; GCC/Clang). |
| `--lint` | run a clang-tidy post-pass; warnings are reported, not fatal. |
| `--version` / `--help` | print the version / print this help. |

There is one verb that never appears in the help text: `vcpm colors`.