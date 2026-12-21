# Dependencies

How vcpm finds, builds, and consumes your project's dependencies. This covers every channel in depth.

## The flow

```sh
vcpm install
```

One command resolves everything declared in `vcpm.json`:

1. **Resolve** — each dependency is pinned to an exact version (or git revision / prebuilt digest) and recorded in `vcpm.lock`.
2. **Build** — dependencies are built through vcpkg into `.dependencies/`. A project-local binary cache makes repeat installs fast.
3. **Consume** — the build reads each dependency's pkg-config metadata for exact include paths, link flags, and transitive defines. Nothing is guessed and no filenames are scanned.

The result is reproducible: the same manifest and lockfile produce the same dependency tree on any machine. The channels are independent, so a project that uses only git, path, or prebuilt deps never invokes vcpkg at all.

## The five sources

| Source   | Declaration                          | Notes |
|----------|--------------------------------------|-------|
| vcpkg    | `"fmt": "^10.0.0"`                   | version ranges resolved against the vcpkg registry; `"*"` accepts any |
| path     | `{"path": "../mymath"}`              | a sibling project with its own `vcpm.json` |
| git      | `{"git": "<url>", "tag": "v1.2"}`    | pinned by `tag` or `rev` |
| registry | `{"registry": "corp", "package": "x"}` | private registries declared in `registries` |
| prebuilt | `{"prebuilt": "<url>", ...}`         | prebuilt binary archives, verified by SHA-256 |

Target-level `deps` (inside a target) name other targets in the same project, and vcpm orders the build so libraries are built before the targets that use them. The SDK channel (`"sdk"`) sits alongside these five; see [SDKs](sdks.md).

### The vcpkg channel

vcpm authors exactly one file for vcpkg, the generated `.dependencies/vcpkg.json`, and runs `vcpkg install` inside `.dependencies/` with the binary cache pointed at `.dependencies/binary-cache`. The version specs in your manifest are resolved against vcpm's own version database: npm-style comparators (`=`, `^`, `~`, `>=`, `<=`, `>`, `<`, `*`, and space-joined ANDs) against `$VCPKG_ROOT/versions/`, with the highest satisfying version winning and port-version breaking ties. Resolved pins are written as overrides, together with a `builtin-baseline` read from your vcpkg checkout's HEAD (never hardcoded).

If there is no probeable registry, the channel uses bare dep names and prints a note about the missing registry, with no overrides. If a registry exists but cannot satisfy a spec, vcpm fails and names the spec before writing any file.

After a successful install, vcpkg's own dependency report is captured into `.dependencies/vcpm-graph.json`. The license gate and the full-closure SBOM read this graph.

### Path dependencies

`{"path": "../mymath"}` names a sibling (or absolute) directory that must have its own `vcpm.json`. If the manifest is missing, vcpm fails and names the path. From there, vcpm merges the dependency's lib targets into your graph:

- only lib targets are merged; a dependency's apps and tests are its own business;
- its sources and include dirs are rewritten into your project's coordinates (absolute entries pass through);
- if two targets share a name, vcpm fails and names both; a cycle fails and names the chain;
- its own vcpkg-channel deps join your map first-wins (your declaration stands); path deps recurse; git/registry deps ride the transitive resolver;
- every app/test in the merged graph uses the dependency's libraries, ordered so dependents' archives come first.

A directory with a `CMakeLists.txt` but no `vcpm.json` takes the CMake bridge: it is configured and built out-of-tree into `.dependencies/ext-cmake/`, then consumed through its pkg-config file (or static-archive discovery). This is how a legacy CMake project joins a vcpm graph without becoming a vcpm project.

### Git dependencies

`{"git": "<url>", "tag": "v1.2.0"}` (or `rev`) clones the repository into `.dependencies/vcpm/<name>/`. It is a full clone, not a shallow one. The pin precedence:

1. a manifest `rev` beats the lock;
2. otherwise the lock's revision holds, even across moved tags;
3. otherwise the tag resolves locally in the cache, or HEAD when unpinned. No fetch happens unless a pin asks for it.

The resolved commit is recorded verbatim in `vcpm.lock` (url + full sha). If the manifest url disagrees with the lock's url, vcpm fails and names both; the lock wins. Only the dependency's lib targets are merged into your graph; its apps and tests are its own business.

### Registry dependencies

Private registries are declared in the top-level `registries` block. Only the root manifest may declare registries; a nested manifest that declares its own fails, and it references the root's table instead:

```json
{
  "registries": {
    "corp-git":  { "kind": "vcpm-git", "url": "https://git.corp.internal/cpp/" },
    "corp-vcpkg": { "kind": "vcpkg", "repository": "https://git.corp.internal/reg.git" }
  },
  "deps": {
    "ml": { "registry": "corp-git", "package": "mathlib", "rev": "a1b2c3d" }
  }
}
```

A `vcpm-git` registry composes `url + "/" + package` and rides the git channel unchanged. A `vcpkg` registry renames the dep key to the package name and rides the vcpkg channel; the registry form carries no version (`tag`/`rev` on a vcpkg-kind dep fails, because vcpkg pins versions, not commits). (`baseline` and `packages` on a vcpkg-kind registry are currently declarative: parsed and validated, but not yet consumed.)

### Prebuilt binaries

`{"prebuilt": "<url>", ...}` fetches a binary archive instead of building:

```json
{
  "deps": {
    "biglib": {
      "prebuilt": "https://artifacts.example.com/biglib-{{version}}-{{os}}-{{arch}}.tar.gz",
      "version": "2.1.0",
      "sha256": "linux-x86_64: abc123...",
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["biglib"]
    }
  }
}
```

The URL template substitutes `{{os}}`, `{{arch}}`, `{{triple}}`, and `{{version}}`. The digest: `sha256` is either a single string or a map keyed `<os>-<arch>` (falling back to `<triple>`). It is required unless you opt out with `"insecureAllowUnverified": true`, which records nothing in the lock. If a digest contradicts the lock, vcpm fails before any fetch. If an archive fails verification, it is deleted, and the error names both the expected and actual digests. Extraction understands `.tar.gz`, `.tar.xz`, `.tar.zst`, and `.zip`; zip-slip entries (paths that would escape the extraction directory) are rejected before anything is written. A cache hit skips the download but still verifies. `"envOverride": "<VAR>"` bypasses the whole lane when the variable is set, in which case you provide your own copy.

## Channel policy: which channel resolves a dep

A string-spec dep (`"fmt": "^10.0.0"`) can ride two channels: the **vcpkg
channel** (vcpkg builds it into `.dependencies/`) or the **system channel**
(the host's pkg-config already provides it). By default vcpm resolves each
one against the host first — a dep the host can provide rides the system
channel (vcpm never asks vcpkg for a port the host already has), and the
rest ride vcpkg. `vcpm doctor` reports the channel and version of every dep
(the provenance report) without fetching anything.

The policy is yours to set. The reserved `resolution` section in `.vcpmrc`
(the machine-local answer book — see [Configuration](config.md)) decides
per-dep and globally which channel wins:

```json
{
  "resolution": {
    "default": "system",
    "deps": { "zlib": "vcpkg", "fmt": "ask" }
  }
}
```

| Policy   | Meaning                                                                     |
|----------|-----------------------------------------------------------------------------|
| `system` | the host's pkg-config resolves it; if the host cannot, vcpm fails naming the dep — the policy is explicit, the reality is not, and a silent fall-through would be a lie |
| `vcpkg`  | the vcpkg channel; skips the system-first filter even when the host resolves it |
| `ask`    | prompts on a TTY (system or vcpkg?); on a non-TTY (CI) falls back to the global default, then to system-first — never blocks |

The per-dep entry wins over the global `default`; with neither declared, the
system-first default applies. The section is validated at load: an unknown
policy value, a non-object section, or an unknown member each fail naming the
offender (the closed set is `ask`, `vcpkg`, `system`). The policy governs
string-spec deps only — path, git, registry, prebuilt, and sdk deps ride
their own channels regardless.

`--use-vcpkg` overrides all of it: it forces the vcpkg channel for every
string-spec dep and suppresses every prompt — the CI/docker guarantee that
nothing silently rides the host. It is mutually exclusive with
`--system-deps`.

## The lockfile

`vcpm.lock` records what resolution actually chose:

- vcpkg-channel versions, verbatim (rendered `version#port-version` when the port-version is non-zero);
- git pins: url + full commit sha (v2 adds transitive `deps` edges);
- prebuilt pins: version + resolved url + verified sha256.

It is deterministic: sorted keys, fixed indent, no timestamps, no paths, so it is byte-identical across runs. A failed install never touches the lock, and a corrupt lock stops the command before vcpkg runs. Commit it, because it is what makes "works on my machine" mean "works on your machine." System dependencies are not recorded (they are the host's business), and path deps appear nowhere (they are consumed in place, with no pin to record).

## Caching

Three caches, three jobs:

- **`.dependencies/binary-cache`** — vcpkg's own artifacts, keyed by vcpkg's ABI hashing. Repeat installs skip the build.
- **`.dependencies/cache/prebuilt/`** — downloaded prebuilt archives, verified on every hit.
- **`~/.vcpm/host-caps.json`** (or `VCPM_CACHE_HOME`) — the host capability probe cache; see [system dependencies](system-dependencies.md).

## System dependencies

Host packages are declared, probed, and reported with install suggestions. vcpm never runs the package manager itself. The full story (detection, probing, distro mode, environment respect) lives in [System dependencies](system-dependencies.md).

## Offline and vendored

`--offline` stops the network lanes:

- **git deps** fail unless vendored. Pass `--vendor-dir <dir>` and vcpm consumes `<vendor>/<name>/` in place with no git invocations (the lock stays untouched; nothing is invented). `--vendor-dir` without `--offline` fails and names the pairing.
- **prebuilt deps** fail on a cache miss, naming the cache path; a cache hit still verifies.

The vcpkg channel's own network behavior is vcpkg's business under `--offline`. vcpm's offline behavior applies to the git and prebuilt lanes.

## Next steps

- [SDKs](sdks.md) — the vendor-SDK channel.
- [The manifest](the-manifest.md) — declaring dependencies precisely.
- [CLI reference](cli.md) — `install`, `add`, `remove`, `doctor`.