# Licenses

Two commands deal with licenses: `vcpm sbom` reports them, and the license policy gates them. Both use the same resolved graph as the build.

## Declaring your license

```json
{
  "name": "hello",
  "version": "1.0.0",
  "license": "MIT"
}
```

The project's own SPDX expression is passed into the pkg-config export and the SBOM root component. (The version field is optional, but pkg-config 3.x requires a `Version:` in exported `.pc` files, so declaring one keeps the export valid.)

## The license policy

The `licensePolicy` block is a closed rule set the compliance gate evaluates across the full transitive dependency closure:

```json
{
  "licensePolicy": {
    "allow": ["MIT", "Apache-2.0", "BSD-*"],
    "deny": ["GPL-*", "AGPL-*"],
    "allowUnknown": false,
    "ignoreDevDeps": true,
    "ignoreScopes": ["ci", "qa"]
  }
}
```

The rules:

- **`deny`** — glob patterns of forbidden SPDX ids. An explicit deny match fails the gate with the provenance chain: which dep pulled it in, and from where.
- **`allow`** — glob patterns of permitted SPDX ids. Currently declarative: the schema validates the field, while today's gate enforces `deny`, `allowUnknown`, and the scope exemptions.
- **Globs** mean `*` wildcards plus exact matches; no `?`, no character classes.
- **`allowUnknown`** — absent means true: a policy that says nothing about unknown licenses does not forbid them. Set it to `false` to make an unlicensed dep fail.
- **`ignoreDevDeps`** — absent means false: dev/test-scoped deps are gated by default. `true` is the explicit opt-out.
- **`ignoreScopes`** — the scope names the gate exempts (dev, ci, qa, or whatever your scopes are). An unscoped dep is never exempt; production is always gated.
- **The empty object is valid** — `"licensePolicy": {}` is a policy that gates nothing, and it is meaningful. An absent field means no policy was declared at all.
- **Unknown members are rejected at parse time**, naming the offender; the schema does not silently ignore unknown fields.

## Where the gate runs

- **`vcpm add`** — the pre-check runs before anything is written: a denied dep fails with no changes to disk. The manifest is never touched by a rejected dependency.
- **`vcpm sbom --check-licenses`** — the gate over the resolved graph: a denied or unknown license exits nonzero with the provenance chain, which dep pulled it in, and from where.

## The SBOM

```sh
vcpm sbom                          # CycloneDX to stdout
vcpm sbom --format spdx --out bom.json
vcpm sbom --full-closure           # the full transitive graph
vcpm sbom --check-licenses         # the gate, not a report
```

The emission is deterministic: the same resolved graph produces the same SBOM bytes. A dep's license is included in the SBOM only when a source states it; vcpm never guesses a license, and an unstated license stays unstated.

## Next steps

- [Dependencies](dependencies.md) — the resolved graph the gate reads.
- [CLI reference](cli.md) — `sbom`, `add`.