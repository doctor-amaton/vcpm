# Cross-compilation

One flag moves the whole build to another platform: `--target`. The
manifest stays the same — conditions live in the manifest as data, and the
target axis decides which data applies.

## The target axis

```sh
vcpm build --target x86_64-w64-mingw32
vcpm test  --target aarch64-linux-gnu
```

`--target` accepts a builtin triple or a path to a toolchain JSON file.
The environment carries a default too (`VCPM_TARGET`); the flag beats the
env, and the last flag wins. The axis is stripped before anything else
interprets argv, and it is recognized everywhere a build graph is generated
(`install`, `build`, `test`, `run`, `compdb`, `export`).

Built-in triples:

- `x86_64-w64-mingw32` — Windows (vcpkg triplet `x64-mingw-static`)
- `aarch64-linux-gnu` — Linux ARM64
- `wasm32-emscripten` — WebAssembly
- `aarch64-apple-darwin` — Apple Silicon

Cross builds land under `.build/<triple>/` — the native build never
collides with a cross one.

## Toolchain files

A toolchain JSON is a closed schema:

```json
{
  "triple": "x86_64-w64-mingw32",
  "os": "windows",
  "arch": "x86_64",
  "vcpkg_triplet": "x64-mingw-static",
  "cc": "x86_64-w64-mingw32-gcc",
  "cxx": "x86_64-w64-mingw32-g++",
  "ar": "x86_64-w64-mingw32-ar",
  "sysroot": "/opt/mingw/sysroot",
  "cflags": ["-DWIN32_LEAN_AND_MEAN"],
  "ldflags": ["-static"],
  "emulator": "wine",
  "run_artifact_ext": ".exe"
}
```

Rules: `triple` is required and non-empty (it names the build layout);
at least one compiler (`cc` or `cxx`) must be declared; unknown members are
rejected at parse time, naming the offender. The toolchain file is a closed
schema too.

## vcpkg mapping

The profile's `vcpkg_triplet` maps to vcpkg's `--triplet` during install.
`"none"` bypasses vcpkg entirely. For targets with no vcpkg support, the
result is no dependencies rather than wrong ones.

## Test routing

`vcpm test` routes matched binaries through the profile's `emulator`
(wine, qemu, ...). A cross target with no emulator does not silently run
host binaries: matched binaries are reported `[SKIPPED]`.

## Platform conditionals

A target may carry `when` — an array of platform blocks (built-in target
types only; plugin targets carry their own config instead). Each block is
data with precise semantics:

**Predicates** — `os`, `arch`, `triple`, each an array of strings. A
block matches when EVERY predicate list it carries contains the
platform's value: AND across predicate kinds, OR within a list. A block
with no predicates matches unconditionally.

**Merge fields** — when a block matches, its fields fold into the
target:

- `src`, `defines`, `systemLibs`, `asmFlags`, `exports` APPEND, in
  declaration order within the channel.
- `deps` folds into the project's dependency map FIRST-WINS: the
  top-level declaration stands, and a block can only ADD names no one
  else claimed. Block deps are vcpkg-channel version strings.

```json
{
  "type": "app",
  "src": ["src/main.cpp"],
  "when": [
    { "os": ["windows"], "src": ["src/win/*.cpp"], "systemLibs": ["user32"] },
    { "os": ["linux"],   "systemLibs": ["X11"] },
    { "triple": ["wasm32-emscripten"], "defines": ["PLATFORM_WASM=1"] }
  ]
}
```

Conditions are data, not control flow: a block is evaluated against the
target platform, or it does not apply. On the native platform, matching
blocks merge into the native build — the same manifest, every platform.
A dependency's own manifest folds its blocks under the ROOT's platform
identity, exactly once.

## Next steps

- [The manifest](the-manifest.md) — `when` blocks and target fields.
- [Dependencies](dependencies.md) — how the target axis drives vcpkg.