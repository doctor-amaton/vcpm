# CLI reference

Every command, grouped by what you're trying to do. Each command takes an
optional manifest path (default: `vcpm.json` in the current directory).

## The daily loop

### `vcpm init [--app|--lib]`

Scaffold a new project in the current directory: `vcpm.json`,
`src/main.cpp`, `tests/test_smoke.cpp`, and `.clangd` for editor support.
Refuses to overwrite — a scaffold never clobbers.

### `vcpm build [vcpm.json]`

Generate `.build/build.ninja` from the manifest and run Ninja. Also births
`.build/compile_commands.json` (the editor contract).

### `vcpm run [name]`

Build, then run the `start` script — or any script you declared:
`vcpm run lint`.

### `vcpm test [arg]`

Build, then run the `test` script. With an argument, three shapes:

- `vcpm test` — build everything, run the `test` script.
- `vcpm test <file>` — `<file>` is the manifest to test.
- `vcpm test <pattern>` — build everything, run only test binaries whose
  name contains `<pattern>`.

Test output is shown through a 40-line tail — enough signal, no firehose.

## Dependencies

### `vcpm install [vcpm.json]`

Fetch and build dependencies into `.dependencies/` via vcpkg, with a
project-local binary cache. Runs a host-prerequisite preflight first
(`--no-preflight` skips it). With `--prefix <dir>`, also builds and stages
the manifest's `install` block into `<dir>` (`--dry-run` announces only).

### `vcpm add <name>[@spec] [vcpm.json]`

Declare a dependency and rewrite `vcpm.json` (formatting and key order
preserved). Options: `--git <url> [--tag|--rev]`, `--path <dir>`,
`--registry <reg> --package <pkg>`, `--scope <name>|--dev`. The license
policy is checked before anything touches disk.

### `vcpm remove <name> [vcpm.json]`

Excise a declared dependency from `vcpm.json`; the result re-validates
before the write.

### `vcpm doctor [vcpm.json]`

Report the host prerequisites the dependency graph demands — package
managers, headers, tools. Exits nonzero when one is missing, so CI can gate
on it.

### `vcpm uninstall [vcpm.json]`

Remove what a previous `vcpm install --prefix` placed: every file is
hash-verified against the receipt before removal; tampered or foreign files
are kept. Prefix comes from `--prefix <dir>` or `VCPM_PREFIX`.

## Editor integration

### `vcpm compdb [--link] [vcpm.json]`

Generate `.build/compile_commands.json` on demand. `--link` also places a
root-relative symlink — the convention clangd, VS Code, and Neovim expect.

### `vcpm export <ide> --out <dir> [vcpm.json]`

Lower the resolved dependency graph into a canonical deterministic JSON IR
(`export-ir.json`) and render an IDE template bundle from it. `<ide>` is
`vs2022` or `xcode`. Templates resolve at runtime: `--template-dir <path>`,
then `$VCPM_TEMPLATE_PATH/<ide>`, then `~/.local/share/vcpm/templates/<ide>`.
No templates ship in the repo — the export dies honestly, naming every
location it searched, rather than silently exporting IR only.

## Shipping

### `vcpm package [--format tar.zst|zip] [--prefix <dir>]`

Bundle a staged install tree into a release archive. Every file is verified
against the receipt first; the tar.zst channel is byte-identical across runs
(sorted members, fixed mtime and ownership, deterministic compression).

### `vcpm sbom [--format cyclonedx|spdx] [--out <file>]`

Emit a software bill of materials for the resolved graph. `--check-licenses`
runs the license policy gate instead; `--full-closure` widens emission to
the full transitive graph.

### `vcpm validate <vcpm.json>`

Parse and schema-check a manifest; exits nonzero on any diagnostic. The
fast way to check a manifest edit.

### `vcpm config [--check|--non-interactive] [vcpm.json]`

Resolve the manifest's `config` block into `.vcpmrc`. Prompts on a TTY
(validating paths before saving); never blocks in CI.

## Global flags

| Flag | Meaning |
|------|---------|
| `--target <triple\|path>` | the platform identity for `when` blocks: a builtin triple (`x86_64-w64-mingw32`, `aarch64-linux-gnu`, `wasm32-emscripten`, `aarch64-apple-darwin`) or a toolchain JSON. Env: `VCPM_TARGET`. Cross builds land under `.build/<triple>/`. |
| `--system-deps` | distro mode: install declared `systemDependencies` through the system package manager. |
| `--offline` | never reach the network; fail honestly instead. |
| `--respect-env` | honor environment overrides for build settings. |
| `--sanitize [address,undefined,...]` | enable sanitizers. |
| `--version` / `--help` | the version stamp / this text. |

There is one verb that never appears in the help text: `vcpm colors`.
Some laws are meant to be discovered.