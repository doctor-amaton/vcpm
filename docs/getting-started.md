# Getting started

## What is vcpm?

vcpm builds C and C++ projects from a single manifest file, `vcpm.json`.
You describe what your project contains (apps, libraries, tests, custom build
steps like shader compilation); vcpm resolves dependencies, generates Ninja
build files, and runs the build. There are no CMakeLists and no hand-written
build files — the manifest describes everything.

The workflow:

```sh
vcpm init      # scaffold a project
vcpm install   # fetch dependencies
vcpm build     # compile
vcpm test      # run tests
```

## Installing vcpm

Build from source (you need a C++20 compiler, GNU Make, and Ninja):

```sh
git clone https://github.com/miguelamaton/vcpm.git
cd vcpm
make
sudo make install        # or: make install PREFIX=/usr
```

This installs `vcpm`, `vcpm-plugin-glsl`, and the man pages. Dependencies are
resolved with [vcpkg](https://vcpkg.io/), which must be on your `PATH` for
vcpkg-channel deps. Set `VCPKG_ROOT` to your vcpkg checkout to enable version
pinning against its registry. Without it, vcpkg-channel deps use bare names
and vcpm prints a note about the missing registry.

## Your first project

```sh
mkdir hello && cd hello
vcpm init --app
```

`vcpm init` scaffolds a small, buildable project: `vcpm.json`,
`src/main.cpp`, `tests/test_smoke.cpp`, a `.clangd` so your editor gets
code intelligence, and a `.gitignore` covering the generated directories.
If the directory already looks like a project, init stops without
overwriting anything. An existing `.gitignore` keeps its contents — vcpm
just appends the two lines it needs.

Then the loop:

```sh
vcpm install   # resolve and build dependencies into .dependencies/
vcpm build     # generate .build/build.ninja and compile
vcpm run       # run the "start" script (or: vcpm run <name>)
vcpm test      # build everything, run the "test" script
```

`vcpm test` also accepts an argument: a path to a different manifest, or a
substring that filters which test binaries run (`vcpm test math` runs only
binaries with "math" in the name).

## Where things live

| Path          | What it is                                        |
|---------------|---------------------------------------------------|
| `vcpm.json`   | your manifest — the source of truth               |
| `vcpm.lock`   | resolved versions, git revisions, digests         |
| `.build/`     | generated build files, objects, binaries          |
| `.dependencies/` | resolved dependencies (vcpkg layout)           |
| `.vcpmrc`     | machine-local settings from the `config` block    |

`.build/` and `.dependencies/` are generated — delete them freely; the next
`vcpm build` / `vcpm install` regenerates them. Add both to your `.gitignore`.

## Checking your host

Not sure your machine can build the project? `vcpm doctor` reports the host
prerequisites your dependencies need, and whether they're installed. It exits
nonzero when something is missing, so CI can gate on it.

## Next steps

- [The manifest](the-manifest.md) — what you can declare in `vcpm.json`.
- [CLI reference](cli.md) — every command, grouped by task.
- [Dependencies](dependencies.md) — how resolution works.