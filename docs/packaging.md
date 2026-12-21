# Packaging

From a built project to a shippable artifact: stage it, bundle it, and remove it. Each step is verified by hash.

## Staging: `vcpm install --prefix`

```sh
vcpm install --prefix /opt/hello          # build + stage
vcpm install --prefix /opt/hello --dry-run  # announce only
```

With `--prefix`, install builds the project and stages the manifest's `install` block into `<prefix>`:

- apps → `<prefix>/bin/<name>`
- libs → `<prefix>/lib/lib<name>.a` (static) or `lib<name>.so` (shared)
- `publicIncludeDirs` → `<prefix>/include/<name>/` (contents, the consumable layout)
- every lib target also gets a pkg-config file (`<prefix>/lib/pkgconfig/<name>.pc`, `Version:` always stamped), so installed libraries are consumable by any pkg-config-aware toolchain
- assets → glob-expanded from `<from>` into `<prefix>/<to>/`

Every staged file is recorded in a SHA-256 receipt at `<prefix>/share/<name>/.vcpm-receipt.json`. The receipt is self-describing: it rides the archive, so the recipient can verify and uninstall.

## Bundling: `vcpm package`

```sh
vcpm package --format tar.zst --prefix /opt/hello
vcpm package --format zip --prefix /opt/hello
```

Package bundles the staged tree into a distributable archive. The receipt is the manifest of record: every listed file is verified (existence + SHA-256; a mismatch fails and names the file with the expected and actual hashes) before anything is bundled.

The tar.zst format is byte-identical across runs: sorted members, fixed mtime, fixed ownership, deterministic compression. The same tree packages to the same bytes every time.

## Shipping a Linux app: `vcpm package --format appimage`

```sh
vcpm package --format appimage --prefix /opt/hello
```

The appimage format stages a self-contained `AppDir` instead of an archive:

```
hello.AppDir/
├── AppRun              ← launcher (sets LD_LIBRARY_PATH, execs the app)
├── hello.desktop       ← desktop entry
├── .DirIcon            ← icon (when the project ships one)
└── usr/
    ├── bin/hello       ← your app
    └── lib/            ← your project's shared libs, bundled
```

Your app's shared libraries are bundled into `usr/lib`, so the AppDir runs from any directory without the source tree — no system-dependency roulette. If `appimagetool` is installed, vcpm finalizes a `hello.AppImage`; otherwise it keeps the plain AppDir and prints how to run it. Install `appimagetool` when you want the single-file `.AppImage`.

## Removing: `vcpm uninstall`

```sh
vcpm uninstall --prefix /opt/hello
# or: VCPM_PREFIX=/opt/hello vcpm uninstall
```

Uninstall removes only the files the receipt proves vcpm placed: every file is hash-verified before removal. Tampered files are kept — if the hash does not match the receipt, vcpm did not place it, so vcpm does not touch it. Foreign files in the prefix are invisible to uninstall, by design.

## The receipt, in one picture

```
<prefix>/
├── bin/hello                    ← staged app
├── lib/libmathlib.a             ← staged lib
├── include/mathlib/...          ← public headers
└── share/hello/
    └── .vcpm-receipt.json       ← receipt (SHA-256 per file)
```

## Next steps

- [The manifest](the-manifest.md) — the `install` block.
- [CLI reference](cli.md) — `install`, `package`, `uninstall`.