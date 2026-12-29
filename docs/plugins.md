# Plugins

A plugin extends the build with a target type vcpm knows nothing about.
The schema holds no product-specific knowledge: shaders, codegen, asset
transforms — whatever the project needs, a plugin declares it and vcpm
orchestrates.

## Declaring a plugin

A top-level `plugins` array declares the plugins a project uses:

```json
{
  "plugins": ["glsl"],
  "targets": {
    "shaders": {
      "type": "glsl",
      "src": ["shaders/tri.vert", "shaders/ui.frag"],
      "outDir": ".build/shaders"
    }
  }
}
```

A bare name (`"glsl"`) resolves to `vcpm-plugin-glsl` on your `PATH`; a
path entry points at a repo-relative executable (its derived name is the
basename minus the `vcpm-plugin-` prefix). Derived names must be unique;
duplicates are rejected at parse time. A target whose `type` is not
app/lib/test/custom MUST name a declared plugin — the binding is
schema-driven, checked at parse time.

A plugin target's fields are the plugin's business: vcpm forwards them
verbatim. Open config, closed protocol.

## The wire protocol (api_version 1)

vcpm invokes the plugin as a child process and speaks JSON over stdio:

**stdin** (vcpm → plugin):

```json
{
  "api_version": 1,
  "project_root": "/abs/path",
  "build_dir": "/abs/path/.build",
  "target_name": "shaders",
  "config": { "src": ["shaders/tri.vert"], "outDir": ".build/shaders" },
  "context": {
    "os": "Linux", "arch": "x86_64", "triplet": "",
    "optimize_level": 0,
    "depsIncludeDirs": [], "depsLibDirs": [], "env": {}
  }
}
```

**stdout** (plugin → vcpm):

```json
{
  "api_version": 1,
  "rules": [{ "name": "glsl_compile", "command": "glslang $in -o $out" }],
  "edges": [{ "outputs": ["generated/tri.spv"], "rule": "glsl_compile" }],
  "exported_outputs": ["generated/tri.spv"]
}
```

`edges` become Ninja build edges; `rules` are lowered into Ninja rules
(namespaced — they may not shadow vcpm's built-ins `cxx`/`ar`/`link`/
`solink`/`custom_*`). `required_tools` and `system_dependencies` let a
plugin declare what the host must provide; an unknown capability is
rejected, naming the offender.

The rules of the wire:

- **Closed schema** — unknown response fields are rejected with precise
  diagnostics. The parser is total: it reports every violation.
- **No CR/LF on the wire** — a newline inside a rule command would
  silently reshape build.ninja; vcpm rejects it.
- **Separate capture** — stdout and stderr are captured separately
  (popen cannot isolate stderr), and the plugin's stderr is passed through
  on failure.

## The GLSL plugin

`vcpm-plugin-glsl` lives in its own repo (the ecosystem law: plugins
live in their own repos, with their own constraints): GLSL sources in,
SPIR-V out. It supports vertex, fragment, and compute stages, and rides
the same protocol any plugin does — it is the reference implementation,
not a special case. Install it on your `PATH` (a bare `"glsl"` entry
resolves there); the examples' plugin case skips honestly without it.

## Writing a plugin

Any executable that speaks the protocol works: read the stdin payload,
emit rules and edges on stdout, exit zero. Keep responses small and
deterministic — vcpm lowers them into build files the same way it lowers
your manifest.

## Next steps

- [The manifest](the-manifest.md) — custom targets (the no-plugin path
  for declared commands) and the `plugins` block.
- [CLI reference](cli.md) — every command.