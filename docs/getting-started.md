# Getting started

## What is vcpm?

vcpm builds C and C++ projects from one declarative manifest — `vcpm.json`.
You describe what your project contains (apps, libraries, tests, custom build
steps like shader compilation); vcpm resolves dependencies, generates Ninja
build files, and runs the build. No CMakeLists, no hand-written build files —
the manifest is the single source of truth.

The workflow is deliberately small:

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

This installs `vcpm`, `vcpm-plugin-glsl`, and the man pages. `vcpm` also
needs [vcpkg](https://vcpkg.io/) on your system for dependency resolution —
set `VCPKG_ROOT` to your vcpkg checkout if it isn't on your `PATH`.

## Your first project

```sh
mkdir hello && cd hello
vcpm init --app
```

`vcpm init` scaffolds a small, buildable project: `vcpm.json`,
`src/main.cpp`, `tests/test_smoke.cpp`, and a `.clangd` so your editor gets
code intelligence for free. It refuses to overwrite anything — a scaffold is
an invitation, never a takeover.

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

`.build/` and `.dependencies/` are generated — delete them freely; they are
reborn on the next `vcpm build` / `vcpm install`. Add both to your `.gitignore`.

## Checking your host

Not sure your machine can build the project? `vcpm doctor` reports the host
prerequisites the dependency graph demands — package managers, headers,
tools — and exits nonzero when something is missing, so CI can gate on it.

## Next steps

- [The manifest](the-manifest.md) — what you can declare in `vcpm.json`.
- [CLI reference](cli.md) — every command, grouped by task.
- [Dependencies](dependencies.md) — how resolution works under the hood.