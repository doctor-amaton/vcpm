# Examples

Every example here is a real vcpm project. Read it, or `cd` into it and
build it yourself: `vcpm build`, `vcpm run`, `vcpm test` all work inside
the folder. The dependency examples (`path-dep`, `git-dep`, `prebuilt`,
...) need `vcpm install` first — that is the documented flow, and the
runner does it for you.

`run.sh` is the proof: it copies each example to a temp dir, runs the
real binary against it, and asserts the observable result the docs
promise. It is wired into `make examples` and CI.

One folder per example, named after its case in `run.sh`. Folders with
more than one project (`path-dep`, `git-dep`, `registry-git`, ...) hold
the sibling projects side by side; the consumer lives in `consumer/`.

A few examples are dynamic by nature and have no folder: `init-app`,
`init-lib`, `init-refuses-overwrite`, `version-help` — the example IS
the command (`vcpm init`, `vcpm --version`). The `prebuilt` example's
manifest carries two tokens — `__PREBUILT_ARCHIVE__` and
`__PREBUILT_SHA256__` — that `run.sh` replaces at runtime: the fixture
archive is compiled and packed per machine (a prebuilt `.a` is not
byte-stable across toolchains), so the real path and the real digest
can only be known when the example runs. Everything else — the dep
shape, the subpaths, the link name — is exactly what you would write.
