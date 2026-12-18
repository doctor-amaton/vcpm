# Build shapes

How vcpm shapes the compilation itself: feature detection, symbol visibility, precompiled headers, unity batching, modules, assembly, ordering, and optimization. Each of these is a manifest field. You declare what you mean, and vcpm turns it into the right flags. If a field is misdeclared, vcpm rejects it at parse time.

## Configure probes

Not every feature exists on every host. The `probes` block measures the active toolchain at generation time and writes the verdicts into a generated header:

```json
{
  "probes": {
    "header": "vcpm_config.h",
    "checks": [
      { "define": "HAVE_SYS_EPOLL_H", "hasHeader": "sys/epoll.h" },
      { "define": "HAVE_MEMFD_CREATE", "hasSymbol": "memfd_create",
        "headers": ["sys/mman.h"] },
      { "define": "HAVE_AVX2", "compiles": "#include <immintrin.h>\nstatic int f(){ return 0; }" }
    ]
  }
}
```

Each check has a `define` (required) and exactly one measurement kind:

- `hasHeader` — the header exists (probed with `-fsyntax-only`),
- `hasSymbol` — the symbol links (probed with a full compile+link),
- `compiles` — a raw snippet compiles.

Optional `headers` preincludes apply to any check. The verdicts land in `<build_dir>/generated/<header>` as `#define <NAME> 1` / `/* #undef <NAME> */` lines, written only when the bytes change, so an unchanged host never triggers a rebuild. The generated dir is added to every built-in app/lib/test target's include path automatically, so your code just `#include "vcpm_config.h"` and branches on what the host reported.

If a measurement fails, it is recorded as a verdict and the build continues. That is the point: a missing feature should not stop the build.

## Symbol exports

A shared library can declare exactly which symbols leave the building:

```json
{
  "targets": {
    "mylib": {
      "type": "lib",
      "linkage": "shared",
      "src": ["src/*.cpp"],
      "exports": ["api_init", "api_deinit"]
    }
  }
}
```

The emitter writes the platform's export map — a GNU version script (`.ver`), an Apple exported-symbols list (`.exp`), or an MSVC module definition (`.def`) — and wires it into the link. Everything not declared is demoted to local visibility.

Names must follow the linker-symbol shape (`[A-Za-z_][A-Za-z0-9_$]*`). A name that isn't a valid identifier is rejected at parse, because `"foo; local: *"` would be a version-script directive disguised as an identifier. `exports` belongs to lib targets (apps, tests, and custom targets are rejected if they name it), and it is a `when`-merge channel too.

## Precompiled headers

```json
{ "type": "app", "src": ["src/*.cpp"], "pch": "std_pch.h" }
```

vcpm stages the header under `.build/pch/<target>/`, compiles the `.gch` beside the staged copy, and injects it with `-include` on every compile edge of the target. Editing the header rebuilds the target: the original header is a declared input of every compile edge (the freshness oracle), while the staged copy and `.gch` ride order-only for ordering. It is per-target, so a target without `pch` stages nothing. (MSVC uses a different mechanism; it is not supported there yet.)

## Unity builds

```json
{ "type": "app", "src": ["src/*.cpp"], "unity": 4 }
```

Sources group into consecutive chunks of N, and each batch becomes one generated translation unit of `#include` lines, compiled once. Four sources with `unity: 2` produce two objects instead of four, which builds faster with the same semantics and the same depfile freshness. The integer must be at least 1, and unity batching refuses assembly sources (it compiles C++ translation units).

## C++20 modules

```json
{ "type": "app", "src": ["src/main.cpp"], "modules": ["src/foo.cppm"] }
```

Module interfaces compile to objects with their build-info side effects, and importer edges declare the interface objects as inputs, so editing an interface rebuilds every importer. The mechanism is translated per the probed toolchain family (GCC's implicit cache vs clang's explicit module files): the manifest says `modules`, and the emitter speaks your compiler's dialect. Single-level for now — an interface importing another interface is not yet supported.

## Assembly

Three channels, keyed by extension:

- `.s` — GAS, assembled directly (no preprocessor: no include dirs, no defines),
- `.S` — GAS with the C++ driver's preprocessor (includes and defines apply; depfile-tracked),
- `.asm` — NASM.

```json
{
  "type": "app",
  "src": ["src/*.cpp", "src/*.asm"],
  "asmFlags": ["-Wa,--noexecstack"],
  "nasmFormat": "elf64"
}
```

`asmFlags` apply to the target's assembly edges as-is. `nasmFormat` overrides the inferred NASM output format; left empty, vcpm infers it from the active triple (`elf64`, `win64`, `macho64`, ...). A non-x86 triple with no override fails and names both ways to fix it. A `.asm` source needs nasm on PATH; if nasm fails, the error surfaces through Ninja. (MSVC's MASM channel is not built; vcpm reports this clearly.)

## Target ordering

```json
{
  "codegen": { "type": "custom", "cmd": "true", "inputs": ["gen.in"],
               "outputs": ["gen.out"] },
  "app": { "type": "app", "src": ["src/*.cpp"], "after": ["codegen"] }
}
```

`after` names any declared target (plugin targets included). It is pure ordering: the named targets' outputs ride as order-only deps onto every edge of the declaring target, so the build waits, but the outputs never become compile inputs. A name that doesn't match a declared target is rejected at parse time.

## Profiles and optimization

```json
{ "profile": "release" }
```

The top-level `profile` is a closed domain — `debug`, `release`, `relwithdebinfo`, `size` — translated to the toolchain's own flags (`-O0 -g`, `-O3 -DNDEBUG`, `-O2 -g`, `-Os` on GCC/Clang). It also relocates the build tree: `.build/<profile>` natively, `.build/<triple>/<profile>` under the target axis. Profiles never collide, and both trees survive side by side.

`profile` and top-level `optimize` are mutually exclusive; pick one. Per-target `optimize` (0..3) overrides the global setting on that target's compile edges only.

## Next steps

- [The manifest](the-manifest.md) — every field in one place.
- [Cross-compilation](cross-compilation.md) — the target axis these shapes ride.