# Dependencies

How vcpm finds, builds, and consumes your project's dependencies.

## The flow

```sh
vcpm install
```

One command resolves everything declared in `vcpm.json`:

1. **Resolve** — each dependency is pinned to an exact version (or git
   revision / prebuilt digest) and recorded in `vcpm.lock`.
2. **Build** — dependencies are built through vcpkg into
   `.dependencies/`, using a project-local binary cache so repeat installs
   are fast.
3. **Consume** — the build reads each dependency's pkg-config metadata:
   exact include paths, link flags, and transitive defines. No filename
   archaeology, no guesswork — the metadata is the contract.

The result is reproducible: the same manifest and lockfile produce the same
dependency tree on any machine.

## The five sources

| Source   | Declaration                          | Notes |
|----------|--------------------------------------|-------|
| vcpkg    | `"fmt": "^10.0.0"`                   | version ranges resolved against the vcpkg registry; `"*"` accepts any |
| path     | `{"path": "../mymath"}`              | a sibling project with its own `vcpm.json` |
| git      | `{"git": "<url>", "tag": "v1.2"}`    | pinned by `tag` or `rev` |
| registry | `{"registry": "corp", "package": "x"}` | private registries declared in `registries` |
| prebuilt | `{"prebuilt": ...}`                  | prebuilt binary archives, verified by SHA-256 |

Target-level `deps` (inside a target) name other targets in the same
project — `vcpm` orders the build so libraries land before their consumers.

## The lockfile

`vcpm.lock` records what resolution actually chose: exact versions, git
revisions, prebuilt digests. Commit it. It is what makes "works on my
machine" mean "works on your machine" — the same inputs, the same tree.

## System dependencies

Some things are better installed by the OS than built from source: package
managers, system libraries, tools. Declare them in `systemDependencies` and
install them with:

```sh
vcpm install --system-deps
```

vcpm uses the host's package manager (detected automatically) and reports
what it did. `vcpm doctor` tells you what the graph demands before you
install anything.

## Offline and air-gapped

`--offline` makes every network-touching step fail honestly instead of
reaching out. Combined with a warm binary cache and vendored path/git
dependencies, vcpm builds in environments that never see the internet.

## Next steps

- [The manifest](the-manifest.md) — declaring dependencies precisely.
- [CLI reference](cli.md) — `install`, `add`, `remove`, `doctor`.