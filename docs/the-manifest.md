# The manifest

`vcpm.json` is the single source of truth for your project. This page walks
through it field by field, with working examples.

## A complete little project

```json
{
  "name": "hello",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "hello": {
      "type": "app",
      "src": ["src/*.cpp"],
      "deps": ["mathlib"]
    },
    "mathlib": {
      "type": "lib",
      "src": ["src/math/*.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "tests": {
      "type": "test",
      "src": ["tests/*.cpp"],
      "deps": ["mathlib"]
    }
  },
  "deps": { "fmt": "^10.0.0" },
  "scripts": {
    "start": ".build/bin/hello",
    "test": ".build/bin/test_runner"
  }
}
```

Everything else is optional. Rules that apply everywhere:

- **Multi-word keys are camelCase** — `includeDirs`, not `include_dirs`.
- **Unknown fields are rejected at parse time**, with `file:line:col`
  diagnostics, so a typo is caught immediately rather than at build time.
- **Globs work** in `src` and asset paths (`tests/*.cpp`).

## Top-level fields

| Field                | What it does                                          |
|----------------------|-------------------------------------------------------|
| `name`               | the project name (required)                           |
| `version`            | your project's version                                |
| `std`                | the language standard: `"c++17"`, `"c++20"`, or `"c++23"` |
| `warnings`           | `true` turns on `-Wall -Wextra` (or `/W4` on MSVC)    |
| `optimize`           | optimization level, an integer `0`..`3`               |
| `profile`            | build profile: `debug`, `release`, `relwithdebinfo`, or `size` |
| `defines`            | preprocessor definitions, e.g. `["FOO=1"]`            |
| `license`            | your project's license (SPDX)                         |
| `licensePolicy`      | the copyleft gate for dependencies                    |
| `deps`               | project dependencies (see below)                      |
| `sdks`               | external SDKs the build may need                      |
| `targets`            | what the project builds                               |
| `scripts`            | named commands (`start`, `test`, anything you like)   |
| `systemDependencies` | host packages the project needs                       |
| `plugins`            | declared build plugins                                |
| `install`            | what `vcpm install --prefix` stages                   |
| `registries`         | private package registries                            |
| `probes`             | capability probes for the host environment            |
| `config`             | machine-local settings (see `vcpm config`)            |
| `favoriteColor`      | the easter egg — `vcpm colors` knows it               |

## Targets

Each entry in `targets` is a name plus a `type`:

- **`app`** — an executable. `src` lists sources or globs.
- **`lib`** — a library. Add `"linkage": "static"` (default) or
  `"shared"`. `publicIncludeDirs` propagates to anything that depends on it.
- **`test`** — a test binary. `vcpm test` runs them (see the CLI reference).
- **`custom`** — any command, declared with `cmd`, `inputs`, and `outputs`:
  shader compilation, codegen, asset transforms. vcpm's schema holds no
  product-specific knowledge; a custom target is just a declared recipe with
  dependencies between steps.

Target fields: `type`, `src`, `deps` (names of other targets in this
project), `includeDirs`, `publicIncludeDirs`, `linkage`, `pch`, `unity`,
`modules`, `asmFlags`, `nasmFormat`, `optimize`, `exports`, `after`,
`defines`, `when`, and — for custom targets — `cmd`, `inputs`, `outputs`.

A custom target looks like this:

```json
{
  "shaders": {
    "type": "custom",
    "cmd": "glslangValidator -V {{in}} -o {{out}}",
    "inputs": ["shaders/*.vert", "shaders/*.frag"],
    "outputs": ["generated/{{stem}}.spv"]
  }
}
```

(`cmd` is any command the shell can run; `-V` is what makes glslangValidator
emit SPIR-V, and the input globs carry the stage in their extensions. A
plugin target — the typed, protocol-driven path for GLSL — is described in
[Plugins](plugins.md).)

The command template uses three placeholders — `{{in}}`, `{{out}}`, and
`{{stem}}` — which the emitter translates into real Ninja references.
Outputs containing `{{stem}}` are a template (one build step per input);
literal outputs run in batch (one step, all inputs). The shape determines
the behavior; there is no mode flag.

## Dependencies

Top-level `deps` maps dependency names to a source. Five kinds:

```json
{
  "registries": {
    "corp-git": { "kind": "vcpm-git", "url": "https://git.corp.internal/cpp/" }
  },
  "deps": {
    "fmt":    "^10.0.0",
    "mymath": { "path": "../mymath" },
    "net":    { "git": "https://github.com/example/net.git", "tag": "v1.2.0" },
    "corp":   { "registry": "corp-git", "package": "telemetry" }
  }
}
```

- **A bare version string** (`"fmt": "^10.0.0"`) is a vcpkg dependency.
  `"*"` accepts any version.
- **`path`** — a sibling (or absolute) directory containing its own
  `vcpm.json`.
- **`git`** — a repository URL, pinned with `tag` or `rev`.
- **`registry`** — a package from a private registry declared in
  `registries`.
- **`prebuilt`** — a prebuilt binary archive, verified by SHA-256.

Dependencies are resolved into `.dependencies/` by `vcpm install` and
consumed through pkg-config, which gives exact include paths, link flags,
and transitive defines rather than guesswork.

## Scripts

`scripts` maps names to shell commands, run from the project root:

```json
{
  "scripts": {
    "start": ".build/bin/hello",
    "test":  ".build/bin/test_runner",
    "lint":  "clang-tidy src/*.cpp"
  }
}
```

`vcpm run` runs `start` (or any named script); `vcpm test` runs `test`.
Two tokens are substituted in every script before the shell sees it:
`{deps_inc}` and `{deps_lib}` expand to the resolved dependency flags.

## Platform conditions

A target may carry `when` — an array of platform blocks. Each block matches
on `os`, `arch`, or `triple` predicates and, when it matches, merges fields
into the target: `src`, `defines`, `systemLibs`, `asmFlags`, and `exports`
append, while `deps` merges first-wins (your top-level declaration stands):

```json
{
  "type": "app",
  "src": ["src/main.cpp"],
  "when": [
    { "os": ["windows"], "src": ["src/win/*.cpp"], "systemLibs": ["user32"] },
    { "os": ["linux"],   "systemLibs": ["X11"] }
  ]
}
```

Conditions are data, not control flow — evaluated against the target
platform (native by default; `--target` selects another), or they don't
apply.

## The install block

`vcpm install --prefix <dir>` stages your product into a directory:

```json
{
  "install": {
    "targets": ["hello", "mathlib"],
    "assets": [{ "from": "share/hello/*", "to": "share/hello" }]
  }
}
```

`targets` names the DECLARED app/lib targets to stage (`bin/`, `lib/`,
`include/`; listing a test or custom target is an error); `assets` copies
files or glob-expanded trees. Every staged file is recorded in a SHA-256
receipt, so `vcpm uninstall` can remove exactly what it placed and nothing
else.

## The config block

`config` declares machine-local settings (paths, toggles) that `vcpm config`
resolves into `.vcpmrc`: it prompts on a TTY (validating before saving) and
never blocks in CI. Each entry requires an `env` variable name, `prompt`
text, and `type`; `default` and `required` are optional.

## Plugins

A plugin extends the build with a target type vcpm knows nothing about.
Declare it in `plugins`, then use it as a target `type`:

```json
{
  "plugins": ["glsl"],
  "targets": {
    "shaders": { "type": "glsl", "src": ["shaders/*.glsl"] }
  }
}
```

A bare name resolves to `vcpm-plugin-<name>` on your `PATH`; a path entry
points at a repo-relative executable. Plugins use a simple stdio protocol
(open config, closed protocol), and vcpm forwards the target's fields
verbatim. Plugins live in their own repos — `vcpm-plugin-glsl` (GLSL →
SPIR-V) is the reference implementation; install it on your `PATH` (see
[plugins.md](plugins.md)).

## Next steps

- [CLI reference](cli.md) — every command, grouped by task.
- [Dependencies](dependencies.md) — resolution, the lockfile, the cache.