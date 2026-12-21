# System dependencies

Not every dependency should be built from source. System libraries,
toolchains, and build tools belong to the OS — and vcpm's job is to know
what you need, check whether the host has it, and tell you exactly what to
run when it doesn't. It never runs the package manager itself.

## Declaring

`systemDependencies` takes two entry shapes:

**Capability names** — from a closed vocabulary vcpm knows how to probe:

```json
{ "systemDependencies": ["autotools", "x11-gl", "perl-core",
                         "python-build", "bison-flex"] }
```

**Package-manager entries** — a label plus the package names per manager:

```json
{
  "systemDependencies": [
    { "name": "udev", "pacman": "systemd-libs", "apt": "libudev-dev" }
  ]
}
```

Recognized managers: `apt`, `dnf`, `pacman`, `brew`, `winget`. Unknown
members are rejected at parse time, listing the known ones.

## Detection and probing

vcpm detects the host's package manager by probing `command -v` in a
fixed order — apt, dnf, pacman, brew, winget (native distro managers
before user-level ones; a box with both apt and brew is apt-managed).
If vcpm can't detect one, it reports unknown rather than guessing.

Installed-ness is queried per manager the way that manager answers best
(dpkg-query for apt, rpm -q for dnf, pacman -Q for pacman, brew list for
brew, winget list for winget). A capability's checks all must hold, or the
capability is missing.

## The report

When something is missing, vcpm prints the exact install command for your
detected manager:

```
vcpm: error: 1 host prerequisite(s) missing:
vcpm:   - autotools  (install: sudo pacman -S autoconf automake libtool autoconf-archive)
```

The suggestion is the exact, copy-pasteable command for your detected
manager — you run it yourself. vcpm never runs the install side itself (the
PM law: querying is elevation-free and vcpm runs it freely; installing needs
root, so vcpm only suggests, never executes). `vcpm doctor` reports the same
result on demand, and exits nonzero when a prerequisite is missing, so CI can
gate on it.

`vcpm install` runs this check as a preflight before vcpkg builds
anything, so a missing prerequisite is caught in seconds rather than after
hours of compilation. `--no-preflight` skips it entirely.

## The probe cache

Probe verdicts are cached per OS — `~/.vcpm/host-caps.json`, or wherever
`VCPM_CACHE_HOME` points. Only passing probes are stored; the whole cache
is discarded when the OS identity changes; cache failures are ignored (the
cache is for speed, not a source of truth). A warm cache makes repeat
installs fast.

## Distro mode: `--system-deps`

For distro-packaging workflows, `--system-deps` switches dependency
resolution to the host: string-spec deps resolve against the host's
pkg-config (the `PKG_CONFIG` env var names the binary, else PATH's), with
no triplet scan and no `.dependencies/` demand. An unresolvable dep fails
and names the dep, using the host's own pkg-config.

Its counterpart is `--use-vcpkg` — the opposite pole that forces the vcpkg
channel for every string-spec dep (bypassing the system-first filter, so a
host-resolvable dep still rides vcpkg) with zero prompts: the CI/docker
escape hatch. The two are mutually exclusive. Between them sits the
per-dep channel policy (the `.vcpmrc` `resolution` section — `system`,
`vcpkg`, or `ask`); see [Dependencies](dependencies.md).

## Environment respect: `--respect-env`

`--respect-env` (or `VCPM_DISTRO_MODE=1`) makes the build honor the
environment's toolchain story:

- `CC` / `CXX` / `AR` override the tool names.
- `CXXFLAGS` / `LDFLAGS` are split on whitespace and appended after
  vcpm's own flags, so distro hardening flags apply without conflicting.

Without the switch, vcpm ignores these environment variables and uses its
own flags.

## Next steps

- [Dependencies](dependencies.md) — the vcpkg channel these ride beside.
- [CLI reference](cli.md) — `doctor`, `install`, the global flags.