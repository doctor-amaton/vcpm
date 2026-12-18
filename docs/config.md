# Configuration

Some settings belong to the machine, not the repository: where an SDK
lives, whether a feature is on locally. vcpm's `config` block declares
them; `vcpm config` resolves them into `.vcpmrc`.

## The config block

Each entry is a machine-local setting — an SDK path, a toggle — that
cannot be committed to `vcpm.json`. The closed member set:

| Member     | Required | Meaning                                          |
|------------|----------|--------------------------------------------------|
| `env`      | yes      | the environment variable name                    |
| `prompt`   | yes      | the interactive prompt text                      |
| `type`     | yes      | `path`, `string`, or `bool` (closed enum)        |
| `required` | no       | must the key resolve, or fail fast?              |
| `default`  | no       | the fallback (`~` expands on path types)         |

```json
{
  "config": {
    "vulkanSdk": {
      "env": "VULKAN_SDK",
      "prompt": "Path to your Vulkan SDK",
      "type": "path",
      "required": true
    },
    "buildDocs": {
      "env": "VCPM_BUILD_DOCS",
      "prompt": "Build the documentation?",
      "type": "bool",
      "default": "false"
    }
  }
}
```

## Resolution order

For each key, vcpm takes the first source that answers:

1. **Environment** — the variable named by `env`.
2. **`.vcpmrc`** — the resolved file from a previous run.
3. **`default`** — the entry's default, if declared.
4. **Prompt** — on a TTY only; a `required` key that cannot resolve fails
   with diagnostics.

The result is either complete or a clear failure: if a required key cannot resolve, no values are emitted.

## The TTY gate

Prompting only happens on a TTY. In CI (no TTY), `vcpm config` never blocks:
it resolves from env and `.vcpmrc` only. `--check` and `--non-interactive`
resolve without prompting — the same never-block path.

## What gets saved

Answers from a prompted run persist to `.vcpmrc` — machine-local, and added
to `.gitignore` once (a pre-existing `.gitignore` keeps its contents; the
`.vcpmrc` line is added once, never duplicated). Path-typed answers are
validated before saving: a prompt that names a missing directory fails and
names it, rather than writing an invalid path to disk.

## Next steps

- [The manifest](the-manifest.md) — the `config` block in context.
- [SDKs](sdks.md) — the SDK channel this block often feeds.