# SDKs

Some dependencies don't live in a package manager: a console SDK, a vendor library with its own layout, a toolkit installed by hand. The SDK channel declares them. vcpkg never touches them, and the build is told exactly where they live instead of guessing.

## The idea

Two halves:

1. A **locator** in the top-level `sdks` block: where the SDK might be, and how to use it once found.
2. A **reference** in a dependency position: the dep value `"sdk"` — the dep NAME is the reference to the locator.

```json
{
  "sdks": {
    "mysdk": {
      "env": ["MYSDK_ROOT", "MYSDK_HOME"],
      "includeSubpath": "include",
      "libSubpath": "lib",
      "libsPosix": ["mysdk"],
      "libsWindows": ["mysdk_lib"]
    }
  },
  "targets": {
    "app": {
      "type": "app",
      "src": ["src/*.cpp"],
      "deps": { "mysdk": "sdk" }
    }
  }
}
```

## The locator

Seven optional members:

| Member              | What it means                                              |
|---------------------|------------------------------------------------------------|
| `env`               | ordered env var names; the FIRST one set defines the SDK root |
| `includeSubpath`    | `<root>/<includeSubpath>` is added to the include path       |
| `libSubpath`        | `<root>/<libSubpath>` is added to the link search path       |
| `libsPosix`         | bare lib names → `-l` flags (the resolver owns the `-l`)     |
| `libsWindows`       | the Windows identity takes this pair instead                 |
| `pkgConfigFallback` | pkg-config package name, used ONLY when no env root is found |
| `license`           | optional SPDX declaration (included in the SBOM evidence)    |

Unknown members are rejected at parse time, naming the offender; the schema is closed.

## The reference

The string `"sdk"` is a channel selector wherever a dep value appears: top-level `deps`, a target's `deps` object, or a `when` block's deps. The dep NAME is the reference — `"mysdk": "sdk"` names the `mysdk` locator. A reference to an undeclared SDK is rejected at parse time. Declaration order is irrelevant, because the check runs after the whole manifest is walked.

## How resolution works

For each SDK dep, vcpm probes the `env` list in order:

1. **The config channel first** — the env var's value, then `.vcpmrc`, then a declared default. (An SDK path is exactly the kind of machine-local setting the [config block](config.md) exists for.)
2. **The process environment** as the fallback.

The first non-empty answer defines the root. Then:

- If `pkgConfigFallback` is declared and no root is found, `pkg-config --cflags --libs <name>` takes over. If pkg-config can't satisfy it, the build fails.
- If there's no root and no fallback, the build fails and names every env var it probed.
- If a root is found, vcpm adds `-I<root>/<includeSubpath>`, `-L<root>/<libSubpath>`, and one `-l` per name in `libsPosix` (or `libsWindows` on Windows, chosen by the platform, not by guesswork).

## Per-target vs global

- A target's `deps` object form (`{"deps": {"mysdk": "sdk"}}`) binds the SDK to THAT target: its flags apply to that target's compile and link edges only.
- A top-level `deps` entry (`"mysdk": "sdk"`) applies to every target.

Both lanes coexist. A `when` block can bind an SDK conditionally, and a project that uses only SDKs never touches vcpkg at all — the channels are independent.

## SDK licenses

An SDK locator's `license` declaration is the SDK's evidence in the SBOM. If declared, it is included; if absent, the SBOM says NOASSERTION. vcpm never guesses a license.

## Next steps

- [Configuration](config.md) — the channel that feeds SDK locators.
- [The manifest](the-manifest.md) — the `sdks` block in context.