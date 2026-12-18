# Editor integration

Your editor needs to know about your build. vcpm gives it two ways: the compilation database (for code intelligence) and the export bundle (for full project files).

## compile_commands.json

```sh
vcpm compdb          # write .build/compile_commands.json
vcpm compdb --link   # ...plus a root-relative symlink at the project root
```

The compilation database is the standard format that clangd, VS Code, and Neovim all read. Every editor gets accurate include paths, defines, and flags — the same ones the build uses, because they come from the same generated build file. `--link` places a root-relative symlink at the project root, where editors look for the database by default.

It also happens automatically: `vcpm build` writes the database on every generation, and `vcpm init` scaffolds a `.clangd` pointing at `.build/`, so a fresh project has code intelligence from the start.

## Export bundles

```sh
vcpm export vs2022 --out <dir>
vcpm export xcode  --out <dir>
```

Export lowers the resolved dependency graph into a canonical, deterministic JSON IR (`export-ir.json`) and renders a multi-file IDE bundle from it. Two things happen, in order:

1. **The IR** — the resolved graph (targets, dependencies, include dirs, flags) as deterministic JSON. The same input produces the same bytes.
2. **The bundle** — the IR rendered through an IDE template into the project files VS 2022 or Xcode wants.

### Templates live at runtime

No templates ship in the vcpm repo, so bundles resolve at runtime, in this order:

1. `--template-dir <path>` — the bundle dir itself.
2. `$VCPM_TEMPLATE_PATH/<ide>`
3. `~/.local/share/vcpm/templates/<ide>`

If it isn't found anywhere, the export fails and lists every location it searched; it never silently produces an IR-only export. `--out` is required, because the bundle needs a destination and vcpm won't guess one.

### The target axis

`vcpm export --target <triple|path>` exports the cross view: the IR carries the target platform's identity, so the bundle describes the build you actually run.

## Next steps

- [CLI reference](cli.md) — `compdb` and `export` in context.
- [Cross-compilation](cross-compilation.md) — the target axis.