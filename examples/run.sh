#!/usr/bin/env bash
# examples/run.sh — every documented example, run for real.
#
# The examples/ tree holds real projects: one folder per documented
# example, each a self-contained vcpm project (or sibling projects side
# by side). Read any folder, or cd into it and build it yourself.
#
# This script is the proof: it copies each example to a temp dir, runs
# the real vcpm binary against it, and asserts the observable result
# the docs promise — exit codes, file contents, program output. A case
# passes only if the promise held on this machine. Where the machine
# cannot prove a promise (a missing tool, no vcpkg root, no package
# manager), the case reports an honest SKIP with the reason. A skip is
# never a fake pass.
#
# usage: examples/run.sh [vcpm-path] [glsl-plugin-path]
#        defaults: <repo>/build/vcpm; the glsl plugin is EXTERNAL
#        (vcpm-plugin-glsl on PATH — its own repo; the plugin case skips
#        honestly without it)

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VCPM="${1:-$ROOT/build/vcpm}"
GLSL_PLUGIN="${2:-$ROOT/build/vcpm-plugin-glsl}"

# Each case runs in its own directory under $WORK, so relative binary
# paths would break on the first cd. Resolve once, at the top.
abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *) printf '%s\n' "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")" ;;
    esac
}
VCPM="$(abspath "$VCPM")"
GLSL_PLUGIN="$(abspath "$GLSL_PLUGIN")"

if [ ! -x "$VCPM" ]; then
    echo "examples: vcpm binary not found at $VCPM (run make first)" >&2
    exit 2
fi

# The bundled plugin rides PATH the same way an installed one does.
if [ -x "$GLSL_PLUGIN" ]; then
    PATH="$(dirname "$GLSL_PLUGIN"):$PATH"
    export PATH
fi

# --- harness bookkeeping (same shape as tests/harness.hpp) ----------------

CASES_PASSED=0
CASES_FAILED=0
CASES_SKIPPED=0
CHECKS=0
FAILURES=0
CUR_CASE=""
CUR_FAILS=0
WORK="$(mktemp -d "${TMPDIR:-/tmp}/vcpm-examples-XXXXXX")"

case_begin() {
    CUR_CASE="$1"
    CUR_FAILS=0
}

case_end() {
    if [ "$CUR_FAILS" -eq 0 ]; then
        CASES_PASSED=$((CASES_PASSED + 1))
        printf 'ok   %s\n' "$CUR_CASE"
    else
        CASES_FAILED=$((CASES_FAILED + 1))
        KEEP_ON_FAIL=1
        printf 'FAIL %s (%d assertion(s) failed)\n' "$CUR_CASE" "$CUR_FAILS"
    fi
}

skip() {
    CASES_SKIPPED=$((CASES_SKIPPED + 1))
    printf 'SKIP %s: %s\n' "$1" "$2"
}

_fail() {
    FAILURES=$((FAILURES + 1))
    CUR_FAILS=$((CUR_FAILS + 1))
    printf '  FAIL: %s\n' "$1" >&2
    if [ -n "${2:-}" ]; then
        printf '%s\n' "$2" | head -6 >&2 | sed 's/^/    | /'
    fi
}

# assert <desc> <cmd...> — the command must exit 0.
assert() {
    local desc="$1"
    shift
    CHECKS=$((CHECKS + 1))
    local out code
    out="$("$@" 2>&1)"
    code=$?
    if [ "$code" -ne 0 ]; then
        _fail "$desc (exit $code)" "$out"
    fi
}

# assert_fail <desc> <cmd...> — the command must exit nonzero.
assert_fail() {
    local desc="$1"
    shift
    CHECKS=$((CHECKS + 1))
    local out code
    out="$("$@" 2>&1)"
    code=$?
    if [ "$code" -eq 0 ]; then
        _fail "$desc (expected nonzero exit, got 0)" "$out"
    fi
}

# assert_out <desc> <needle> <cmd...> — exit 0 AND output contains needle.
assert_out() {
    local desc="$1" needle="$2"
    shift 2
    CHECKS=$((CHECKS + 1))
    local out code
    out="$("$@" 2>&1)"
    code=$?
    if [ "$code" -ne 0 ]; then
        _fail "$desc (exit $code)" "$out"
    elif [[ "$out" != *"$needle"* ]]; then
        _fail "$desc (output lacks: $needle)" "$out"
    fi
}

# assert_out_not <desc> <needle> <cmd...> — exit 0 AND output lacks needle.
assert_out_not() {
    local desc="$1" needle="$2"
    shift 2
    CHECKS=$((CHECKS + 1))
    local out code
    out="$("$@" 2>&1)"
    code=$?
    if [ "$code" -ne 0 ]; then
        _fail "$desc (exit $code)" "$out"
    elif [[ "$out" == *"$needle"* ]]; then
        _fail "$desc (output unexpectedly contains: $needle)" "$out"
    fi
}

# assert_err <desc> <needle> <cmd...> — nonzero exit AND stderr/output names the needle.
assert_err() {
    local desc="$1" needle="$2"
    shift 2
    CHECKS=$((CHECKS + 1))
    local out code
    out="$("$@" 2>&1)"
    code=$?
    if [ "$code" -eq 0 ]; then
        _fail "$desc (expected nonzero exit, got 0)" "$out"
    elif [[ "$out" != *"$needle"* ]]; then
        _fail "$desc (error output lacks: $needle)" "$out"
    fi
}

# assert_file <desc> <path> — the file exists.
assert_file() {
    local desc="$1" path="$2"
    CHECKS=$((CHECKS + 1))
    if [ ! -f "$path" ]; then
        _fail "$desc (missing: $path)" ""
    fi
}

# assert_nofile <desc> <path> — the file must not exist.
assert_nofile() {
    local desc="$1" path="$2"
    CHECKS=$((CHECKS + 1))
    if [ -e "$path" ]; then
        _fail "$desc (unexpectedly present: $path)" ""
    fi
}

# assert_contains_file <desc> <path> <needle> — the file contains the needle.
assert_contains_file() {
    local desc="$1" path="$2" needle="$3"
    CHECKS=$((CHECKS + 1))
    if [ ! -f "$path" ]; then
        _fail "$desc (missing: $path)" ""
    elif ! grep -qF -- "$needle" "$path"; then
        _fail "$desc ($path lacks: $needle)" ""
    fi
}

# assert_same <desc> <path-a> <path-b> — byte-identical files.
assert_same() {
    local desc="$1" a="$2" b="$3"
    CHECKS=$((CHECKS + 1))
    if [ ! -f "$a" ] || [ ! -f "$b" ]; then
        _fail "$desc (missing input file)" ""
    elif ! cmp -s "$a" "$b"; then
        _fail "$desc ($a and $b differ)" ""
    fi
}

# run_case <name> — isolate each case in its own directory.
run_case() {
    local name="$1"
    local d="$WORK/$name"
    mkdir -p "$d" || {
        CASES_FAILED=$((CASES_FAILED + 1))
        printf 'FAIL %s (could not create %s)\n' "$name" "$d"
        return
    }
    cd "$d" || return
    case_begin "$name"
}

# use_example <name> — stage the real project folder examples/<name>
# into the case dir. The folder is the example; this only copies it.
use_example() {
    run_case "$1"
    if [ ! -d "$ROOT/examples/$1" ]; then
        CUR_FAILS=$((CUR_FAILS + 1))
        CASES_FAILED=$((CASES_FAILED + 1))
        printf 'FAIL %s (no example folder at examples/%s)\n' "$1" "$1"
        return 1
    fi
    cp -R "$ROOT/examples/$1/." .
}

finish() {
    cd "$ROOT" || true
    if [ "${KEEP_ON_FAIL:-0}" -eq 1 ]; then
        printf '\nworkdir kept for inspection: %s\n' "$WORK" >&2
    else
        rm -rf "$WORK"
    fi
}
trap finish EXIT

# --- the cases -------------------------------------------------------------
#
# Each case is one documented example (or family). The comment names the
# guide it proves. Folder-backed cases stage examples/<case-name>; the
# handful of dynamic cases (vcpm init, --version) have no folder because
# the command itself is the example.

# docs/getting-started.md — "Your first project": init scaffolds a small,
# buildable project; the loop (build, run, test) works on it.
ex_init_app() {
    run_case "init-app"
    assert "init --app exits 0" "$VCPM" init --app
    assert_file "vcpm.json scaffolded" vcpm.json
    assert_file "src/main.cpp scaffolded" src/main.cpp
    assert_file "tests/test_smoke.cpp scaffolded" tests/test_smoke.cpp
    assert_file ".clangd scaffolded" .clangd
    assert_file ".gitignore scaffolded" .gitignore
    assert_contains_file ".gitignore covers .build/" .gitignore ".build/"
    assert_contains_file ".gitignore covers .dependencies/" .gitignore \
        ".dependencies/"
    assert "build exits 0" "$VCPM" build
    assert_file "app binary at .build/bin/app" .build/bin/app
    assert_file "test binary at .build/bin/test_smoke" .build/bin/test_smoke
    assert_out "run prints the scaffold's greeting" "hello from vcpm" \
        "$VCPM" run
    assert_out "test runs the smoke binary" "smoke ok" "$VCPM" test
    case_end
}

# docs/cli.md + docs/getting-started.md — init --lib scaffolds a library
# project that builds and tests.
ex_init_lib() {
    run_case "init-lib"
    assert "init --lib exits 0" "$VCPM" init --lib
    assert_contains_file "manifest declares a lib target" vcpm.json \
        '"type": "lib"'
    assert "build exits 0" "$VCPM" build
    assert_file "static lib at .build/bin/liblib.a" .build/bin/liblib.a
    assert_out "test passes" "smoke ok" "$VCPM" test
    case_end
}

# docs/cli.md — "If the directory already looks like a project, init stops
# without overwriting anything."
ex_init_refuses_overwrite() {
    run_case "init-refuses-overwrite"
    assert "first init exits 0" "$VCPM" init --app
    cp vcpm.json vcpm.json.before
    assert_err "second init refuses" "refusing to overwrite" "$VCPM" init
    assert_same "vcpm.json unchanged after refused init" \
        vcpm.json.before vcpm.json
    case_end
}

# docs/getting-started.md — "An existing .gitignore keeps its contents —
# vcpm just appends the two lines it needs." The folder holds the
# pre-existing .gitignore; init appends to it.
ex_init_gitignore_append() {
    use_example init-gitignore-append || return
    assert "init --app exits 0" "$VCPM" init --app
    assert_contains_file "pre-existing content kept: node_modules/" \
        .gitignore "node_modules/"
    assert_contains_file "pre-existing content kept: my-own-line" \
        .gitignore "my-own-line"
    assert_contains_file ".build/ appended" .gitignore ".build/"
    assert_contains_file ".dependencies/ appended" .gitignore \
        ".dependencies/"
    case_end
}

# docs/cli.md — "Testing": vcpm test <pattern> filters by stem;
# vcpm test <file> runs a different manifest; vcpm run <name> runs any
# declared script.
ex_scripts_and_test_forms() {
    use_example scripts-and-test-forms || return
    assert_out "run <name> runs a declared script" "hello-from-greet" \
        "$VCPM" run greet
    assert_out "test <pattern> runs only matching binaries" "math ok" \
        "$VCPM" test math
    assert_out_not "test <pattern> skips non-matching binaries" "smoke ok" \
        "$VCPM" test math
    assert_out "test <manifest> runs the test script" "smoke ok" \
        "$VCPM" test vcpm.json
    assert_err "test <unmatched pattern> fails honestly" \
        "no test binaries match" "$VCPM" test zzz-no-such-binary
    case_end
}

# docs/the-manifest.md — "A complete little project": the exact manifest
# from the guide validates; building it without installing fails honestly;
# the same project (deps line removed, since vcpkg builds are not gated
# here) builds, runs, and tests.
ex_manifest_complete_project() {
    use_example manifest-complete-project || return
    assert "the guide's manifest validates" "$VCPM" validate vcpm.json
    assert_err "build without install fails honestly" "run \`vcpm install\` first" \
        "$VCPM" build
    grep -v '"deps": { "fmt"' vcpm.json > vcpm.nodeps.json
    mv vcpm.nodeps.json vcpm.json
    assert "build exits 0 (deps line removed)" "$VCPM" build
    assert_file "static lib built" .build/bin/libmathlib.a
    assert_out "run: publicIncludeDirs propagated" "1+2=3" "$VCPM" run
    assert_out "test passes" "math ok" "$VCPM" test
    case_end
}

# docs/the-manifest.md — the custom-target example: cmd/inputs/outputs
# with {{in}}, {{out}}, {{stem}}. Proven with glslangValidator; the
# SPIR-V magic is checked, not just the file's existence.
ex_custom_target_glsl() {
    use_example custom-target-glsl || return
    if ! command -v glslangValidator >/dev/null 2>&1; then
        skip "custom-target-glsl" "glslangValidator not on PATH"
        return
    fi
    assert "build exits 0" "$VCPM" build
    assert_file "tri.spv generated" generated/tri.spv
    assert_file "ui.spv generated" generated/ui.spv
    CHECKS=$((CHECKS + 1))
    local magic
    magic="$(head -c 4 generated/tri.spv | od -An -tx1 | tr -d ' \n')"
    if [ "$magic" != "03022307" ]; then
        _fail "tri.spv is not SPIR-V (magic: $magic, want 03022307)" ""
    fi
    case_end
}

# docs/plugins.md — "Declaring a plugin": plugins: ["glsl"], a target of
# type glsl, outputs in outDir. The bare name resolves to
# vcpm-plugin-glsl on PATH (the build dir is prepended to PATH above).
ex_plugin_glsl() {
    use_example plugin-glsl || return
    if ! command -v glslangValidator >/dev/null 2>&1; then
        skip "plugin-glsl" "glslangValidator not on PATH"
        return
    fi
    if ! command -v vcpm-plugin-glsl >/dev/null 2>&1; then
        skip "plugin-glsl" "vcpm-plugin-glsl not on PATH"
        return
    fi
    assert "build exits 0" "$VCPM" build
    assert_file "tri.vert.spv in outDir" .build/shaders/tri.vert.spv
    assert_file "ui.frag.spv in outDir" .build/shaders/ui.frag.spv
    case_end
}

# docs/getting-started.md + docs/cli.md — "vcpm doctor reports the host
# prerequisites ... exits nonzero when something is missing." The dry-run
# oracle is vcpkg's own client, so this case needs VCPKG_ROOT; without
# it the skip is honest, not a pass.
ex_doctor() {
    use_example doctor || return
    if [ -z "${VCPKG_ROOT:-}" ]; then
        skip "doctor" "VCPKG_ROOT not set (the dry-run oracle needs it)"
        return
    fi
    assert_out "doctor reports the package manager" "package manager" \
        "$VCPM" doctor
    case_end
}

# docs/ides.md + docs/cli.md — "vcpm compdb writes
# .build/compile_commands.json ... --link places a root-relative symlink."
ex_compdb() {
    use_example compdb || return
    assert "build exits 0" "$VCPM" build
    assert_file "compile database in .build/" .build/compile_commands.json
    assert_contains_file "database names the sources" \
        .build/compile_commands.json "main.cpp"
    assert "compdb --link exits 0" "$VCPM" compdb --link
    CHECKS=$((CHECKS + 1))
    if [ ! -L compile_commands.json ]; then
        _fail "root symlink not placed by compdb --link" ""
    fi
    case_end
}

# docs/cli.md — the CLI answers --version and --help.
ex_version_help() {
    run_case "version-help"
    CHECKS=$((CHECKS + 1))
    local ver
    ver="$("$VCPM" --version 2>&1)"
    case "$ver" in
        "vcpm "*.[0-9]*) : ;;
        *) _fail "version output has the wrong shape: $ver" "" ;;
    esac
    assert_out "help lists init" "init" "$VCPM" --help
    assert_out "help lists build" "build" "$VCPM" --help
    assert_out "help lists test" "test" "$VCPM" --help
    case_end
}

# --- Phase 2: build shapes (docs/build-shapes.md) -------------------------

# docs/build-shapes.md — "Configure probes": the guide's exact probes
# block; the app includes the generated header and branches on the
# verdicts. Every verdict the header records, the app must agree with —
# the values are the platform's, the honesty is vcpm's.
ex_probes() {
    use_example probes || return
    assert "build exits 0" "$VCPM" build
    assert_file "the generated header exists" .build/generated/vcpm_config.h
    CHECKS=$((CHECKS + 1))
    local app_out
    app_out="$("$VCPM" run 2>&1)"
    if [ $? -ne 0 ]; then
        _fail "the app runs" "$app_out"
    fi
    # The consistency law: every check the manifest declared gets a verdict
    # line in the header, and the app agrees with it. (The header's include
    # guard is not a verdict — the loop walks the DECLARED defines, not the
    # header's lines.)
    local hdr name hdr_on app_on
    hdr="$(cat .build/generated/vcpm_config.h)"
    for name in HAVE_SYS_EPOLL_H HAVE_MEMFD_CREATE HAVE_AVX2; do
        CHECKS=$((CHECKS + 1))
        hdr_on=no
        app_on=no
        case "$hdr" in
            *"/* #undef $name */"*) hdr_on=no ;;
            *"#define $name 1"*) hdr_on=yes ;;
            *) _fail "the header records no verdict for $name" "$hdr"
               continue ;;
        esac
        case "$app_out" in
            *"$name:on"*) app_on=yes ;;
            *"$name:off"*) app_on=no ;;
            *) _fail "the app reports no verdict for $name" "$app_out"
               continue ;;
        esac
        if [ "$hdr_on" != "$app_on" ]; then
            _fail "the app disagrees with the header on $name" "$app_out"
        fi
    done
    case_end
}

# docs/build-shapes.md — "Symbol exports": a shared lib declares exactly
# which symbols leave the building. The version script is written and the
# link obeys it: declared symbols ride the dynamic symbol table, the rest
# are demoted to local visibility.
ex_exports_shared() {
    use_example exports-shared || return
    if ! command -v nm >/dev/null 2>&1; then
        skip "exports-shared" "nm not on PATH"
        return
    fi
    assert "build exits 0" "$VCPM" build
    assert_file "the shared lib exists" .build/bin/libmylib.so
    assert_file "the GNU version script exists" .build/exports/mylib.ver
    CHECKS=$((CHECKS + 1))
    local dyn all
    dyn="$(nm -D .build/bin/libmylib.so 2>&1)"
    if ! printf '%s\n' "$dyn" | grep -q ' T api_init' ||
        ! printf '%s\n' "$dyn" | grep -q ' T api_deinit'; then
        _fail "declared symbols are exported (dynamic symbol table)" "$dyn"
    fi
    CHECKS=$((CHECKS + 1))
    all="$(nm .build/bin/libmylib.so 2>&1)"
    if ! printf '%s\n' "$all" | grep -q ' t api_helper'; then
        _fail "undeclared symbols are demoted to local visibility" "$all"
    fi
    case_end
}

# docs/build-shapes.md — "Precompiled headers": the header is staged,
# the .gch compiled beside it, and injected with -include — the source
# uses what the pch provides without including it. Editing the header
# rebuilds the target (freshness rides declared inputs).
ex_pch() {
    use_example pch || return
    assert "build exits 0" "$VCPM" build
    assert_file "the header is staged" .build/pch/app/std_pch.h
    assert_file "the .gch is compiled beside it" .build/pch/app/std_pch.h.gch
    assert_out "run: the pch rode the compile" "pch ok" "$VCPM" run
    touch std_pch.h
    assert_out "editing the header rebuilds the target" "CXX" "$VCPM" build
    case_end
}

# docs/build-shapes.md — "Unity builds": four sources with unity: 2
# produce two objects instead of four, with the same semantics.
ex_unity() {
    use_example unity || return
    assert "build exits 0" "$VCPM" build
    CHECKS=$((CHECKS + 1))
    local objs
    objs="$(find .build/obj/app/unity -name '*.o' 2>/dev/null | wc -l)"
    if [ "$objs" -ne 2 ]; then
        _fail "4 sources with unity: 2 produced $objs objects, want 2" ""
    fi
    assert_out "the batched build keeps the semantics" "unity 6" \
        "$VCPM" run
    case_end
}

# docs/build-shapes.md — "Assembly": .asm rides the NASM channel with
# asmFlags and nasmFormat, and links into the app.
ex_asm_nasm() {
    use_example asm-nasm || return
    if ! command -v nasm >/dev/null 2>&1; then
        skip "asm-nasm" "nasm not on PATH"
        return
    fi
    # The example's nasmFormat is elf64 — the x86_64 object format; on
    # any other host triple the object cannot link (ld says so, honestly,
    # but the case should skip BEFORE the build, like test_assembly's
    # arch gate). The fixture is x86_64-only by design.
    case "$(uname -m)" in
    x86_64 | amd64) ;;
    *)
        skip "asm-nasm" "the example's nasmFormat elf64 is x86_64-only"
        return
        ;;
    esac
    assert "build exits 0" "$VCPM" build
    assert_out "the NASM object links and runs" "asm 42" "$VCPM" run
    case_end
}

# docs/build-shapes.md — "Target ordering": after names a declared
# target; the build waits for it (order-only), and the codegen step runs.
ex_target_ordering() {
    use_example target-ordering || return
    assert_out "the codegen step runs" "CUSTOM" "$VCPM" build
    assert_out "run works" "order ok" "$VCPM" run
    case_end
}

# docs/build-shapes.md — "Profiles and optimization": profile release
# relocates the tree (.build/release/), translates to the toolchain's
# flags, and profile + optimize together are rejected.
ex_profiles() {
    use_example profiles || return
    assert "build exits 0" "$VCPM" build
    assert_file "the release tree holds the binary" .build/release/bin/app
    assert_contains_file "release rides -O3" .build/release/build.ninja "-O3"
    assert_contains_file "release rides -DNDEBUG" .build/release/build.ninja \
        "-DNDEBUG"
    assert_out "run works" "prof ok" "$VCPM" run
    assert_err "profile + optimize is rejected" "mutually exclusive" \
        "$VCPM" validate both.json
    case_end
}

# docs/build-shapes.md — "C++20 modules": interfaces compile, importers
# ride declared deps on them, and the app runs. The ladder's
# test_modern_cpp gates this channel per toolchain; this case proves the
# guide's example end-to-end — through the SAME capability probe (the
# flag vcpm emits is -fmodules, riding cppflags; GCC 13 and Apple clang
# cannot ride the whole invocation, and the case skips honestly).
ex_modules() {
    use_example modules || return
    local probe_dir probe_cxx
    probe_dir="$(mktemp -d)"
    printf 'export module probe;\nexport int probe_val() { return 1; }\n' \
        > "$probe_dir/probe.cppm"
    for probe_cxx in g++ clang++; do
        command -v "$probe_cxx" > /dev/null 2>&1 || continue
        # The FIRST compiler present IS vcpm's choice — its verdict decides.
        if "$probe_cxx" -fmodules -std=c++20 -c "$probe_dir/probe.cppm" \
            -o "$probe_dir/probe.o" > /dev/null 2>&1; then
            rm -rf "$probe_dir"
            assert "build exits 0" "$VCPM" build
            assert_out "the module app runs" "mod 42" "$VCPM" run
            case_end
        else
            rm -rf "$probe_dir"
            skip "modules" "the toolchain cannot compile \`export module\` with -fmodules"
        fi
        return
    done
    rm -rf "$probe_dir"
    skip "modules" "no C++ compiler on PATH"
}

# --- Phase 3: dependency channels (docs/dependencies.md) -------------------

# docs/dependencies.md — "Path dependencies": a sibling project's lib
# targets merge into the graph (ambient consumption); its apps and tests
# are its own business and never land in the consumer's build.
ex_path_dep() {
    use_example path-dep || return
    cd consumer
    assert "build exits 0" "$VCPM" build
    assert_file "the dep's lib merged into the build" .build/bin/libmymath.a
    assert_nofile "the dep's app is its own business" .build/bin/mymath_tool
    assert_out "the consumer runs against the merged lib" "path dep 42" \
        "$VCPM" run
    cd ..
    case_end
}

# docs/dependencies.md — "Git dependencies": a repo URL pinned by tag
# clones into .dependencies/vcpm/<name>/ and the lock records url + full
# commit sha. A local path is a valid git URL — the channel proves
# offline. The runner turns libproj/ into a tagged repo; the consumer's
# manifest points at it relatively, no substitution needed.
ex_git_dep() {
    use_example git-dep || return
    if ! command -v git >/dev/null 2>&1; then
        skip "git-dep" "git not on PATH"
        return
    fi
    (
        cd libproj
        git init -q .
        git add -A
        git -c user.name=vcpm-examples -c user.email=ex@example.com \
            commit -qm v1
        git tag v1
    )
    cd consumer
    assert "install exits 0" "$VCPM" install
    assert_file "the lock exists" vcpm.lock
    assert_contains_file "the lock records the url" vcpm.lock "../libproj"
    CHECKS=$((CHECKS + 1))
    local rev
    rev="$(grep -o '"rev": "[a-f0-9]*"' vcpm.lock | cut -d'"' -f4)"
    if [ "${#rev}" -ne 40 ]; then
        _fail "the lock records a full commit sha (got: $rev)" ""
    fi
    assert "build exits 0" "$VCPM" build
    assert_out "the consumer runs against the cloned lib" "git 7" \
        "$VCPM" run
    cd ..
    case_end
}

# docs/dependencies.md — "Prebuilt binaries": a tar.gz fetched over
# file://, verified by SHA-256, consumed through include/lib subpaths.
# A wrong digest fails naming both digests and deletes the tainted
# archive. The fixture archive is compiled and packed at runtime (a
# prebuilt .a is not byte-stable across toolchains), so the runner
# substitutes the two tokens in the manifest: the absolute archive path
# (file:// URLs must be absolute) and the archive's real digest.
ex_prebuilt() {
    use_example prebuilt || return
    if ! command -v sha256sum >/dev/null 2>&1; then
        skip "prebuilt" "sha256sum not on PATH"
        return
    fi
    if ! command -v curl >/dev/null 2>&1; then
        skip "prebuilt" "curl not on PATH"
        return
    fi
    local fcxx=g++
    command -v "$fcxx" >/dev/null 2>&1 || fcxx=clang++
    if ! command -v "$fcxx" >/dev/null 2>&1 || ! command -v ar >/dev/null 2>&1; then
        skip "prebuilt" "no C++ compiler or ar on PATH"
        return
    fi
    "$fcxx" -c -o stage/lib/prebuilt.o stage/lib/src.c
    ar rcs stage/lib/libprebuilt.a stage/lib/prebuilt.o
    (cd stage && tar czf ../biglib-1.0.tar.gz include lib)
    local digest
    digest="$(sha256sum biglib-1.0.tar.gz | cut -d' ' -f1)"
    sed -i "s|__PREBUILT_ARCHIVE__|$(pwd)/biglib-1.0.tar.gz|;
            s|__PREBUILT_SHA256__|$digest|" consumer/vcpm.json
    cd consumer
    assert "install exits 0 (digest verified)" "$VCPM" install
    assert_contains_file "the lock records the verified digest" vcpm.lock \
        "$digest"
    assert "build exits 0" "$VCPM" build
    assert_out "the consumer runs against the prebuilt lib" "prebuilt 99" \
        "$VCPM" run
    # The mismatch lane: a wrong digest fails naming both, deletes the
    # tainted archive, and changes nothing else.
    cd ..
    mkdir -p bad/src
    sed "s|$digest|0000000000000000000000000000000000000000000000000000000000000000|" \
        consumer/vcpm.json > bad/vcpm.json
    cp consumer/src/main.cpp bad/src/main.cpp
    cd bad
    assert_err "a wrong digest fails honestly" "SHA-256 mismatch" \
        "$VCPM" install
    case_end
}

# docs/dependencies.md — "The lockfile": deterministic — the same
# manifest produces a byte-identical lock across runs.
ex_lockfile_deterministic() {
    use_example lockfile-deterministic || return
    if ! command -v git >/dev/null 2>&1; then
        skip "lockfile-deterministic" "git not on PATH"
        return
    fi
    (
        cd libproj
        git init -q .
        git add -A
        git -c user.name=vcpm-examples -c user.email=ex@example.com \
            commit -qm v1
    )
    cd consumer
    assert "first install exits 0" "$VCPM" install
    cp vcpm.lock lock.first
    rm vcpm.lock
    assert "second install exits 0" "$VCPM" install
    assert_same "the lock is byte-identical across runs" lock.first vcpm.lock
    cd ..
    case_end
}

# docs/dependencies.md — "Offline and vendored": --offline stops the git
# lane; --vendor-dir consumes a pre-fetched copy in place; the two flags
# are a pair (each alone fails and names the pairing).
ex_offline_vendor() {
    use_example offline-vendor || return
    if ! command -v git >/dev/null 2>&1; then
        skip "offline-vendor" "git not on PATH"
        return
    fi
    (
        cd libproj
        git init -q .
        git add -A
        git -c user.name=vcpm-examples -c user.email=ex@example.com \
            commit -qm v1
    )
    mkdir -p vendor
    cp -r libproj vendor/vendlib
    cd consumer
    assert_err "offline without a vendor dir fails" "--offline forbids clones" \
        "$VCPM" install --offline
    assert_err "vendor dir without offline fails" "needs '--offline'" \
        "$VCPM" install --vendor-dir ../vendor
    assert "offline + vendor dir: build consumes in place" \
        "$VCPM" build --offline --vendor-dir ../vendor
    assert_out "the vendored lib links" "vendored 3" \
        "$VCPM" run --offline --vendor-dir ../vendor
    assert_nofile "no clone was made" .dependencies/vcpm
    cd ..
    case_end
}

# docs/dependencies.md — "Registry dependencies": a vcpm-git registry
# composes url + package and rides the git channel unchanged. The runner
# turns repos/libproj into a tagged repo; the registry url is relative.
ex_registry_git() {
    use_example registry-git || return
    if ! command -v git >/dev/null 2>&1; then
        skip "registry-git" "git not on PATH"
        return
    fi
    (
        cd repos/libproj
        git init -q .
        git add -A
        git -c user.name=vcpm-examples -c user.email=ex@example.com \
            commit -qm v1
        git tag v1
    )
    cd consumer
    assert "install exits 0" "$VCPM" install
    assert "build exits 0" "$VCPM" build
    assert_out "the consumer runs against the registry dep" "registry 11" \
        "$VCPM" run
    cd ..
    case_end
}

# docs/dependencies.md — the CMake bridge: a directory with a
# CMakeLists.txt but no vcpm.json is configured and built out-of-tree,
# then consumed through its static archive.
ex_path_dep_cmake() {
    use_example path-dep-cmake || return
    if ! command -v cmake >/dev/null 2>&1; then
        skip "path-dep-cmake" "cmake not on PATH"
        return
    fi
    cd consumer
    assert "build exits 0 (the bridge builds out-of-tree)" "$VCPM" build
    assert_out "the consumer runs against the CMake-built lib" "cmake 5" \
        "$VCPM" run
    cd ..
    case_end
}

# --- Phase 4: shipping and the host (docs/cli.md) --------------------------

# docs/cli.md — "install --prefix": staging. The graph is the product:
# build first, stage second. The app and lib land under bin/ and lib/,
# the lib carries its own include namespace and a pkg-config export,
# assets ride the glob, and the receipt hashes everything staged.
ex_install_prefix() {
    use_example install-prefix || return
    local pfx="$WORK/install-prefix/prefix"
    assert "install --prefix exits 0" "$VCPM" install --prefix "$pfx"
    assert_file "the app is staged" "$pfx/bin/hello"
    assert_file "the lib is staged" "$pfx/lib/libmathlib.a"
    assert_file "the lib's headers ride its namespace" \
        "$pfx/include/mathlib/mathlib/math.h"
    assert_file "the pkg-config export is staged" \
        "$pfx/lib/pkgconfig/mathlib.pc"
    assert_contains_file "the .pc records the target prefix" \
        "$pfx/lib/pkgconfig/mathlib.pc" "prefix=$pfx"
    assert_file "the asset is staged" "$pfx/share/hello/readme.txt"
    assert_file "the receipt is staged" \
        "$pfx/share/hello/.vcpm-receipt.json"
    assert_contains_file "the receipt hashes the app" \
        "$pfx/share/hello/.vcpm-receipt.json" "bin/hello"
    case_end
}

# docs/cli.md — "package": a staged prefix becomes a binary package.
# tar.zst is deterministic — the same prefix packages byte-identically.
ex_package() {
    use_example package || return
    local pfx="$WORK/package/prefix"
    assert "install --prefix exits 0" "$VCPM" install --prefix "$pfx"
    assert "package tar.zst exits 0" "$VCPM" package --format tar.zst \
        --prefix "$pfx"
    assert_file "the tar.zst exists" hello-1.0.0.tar.zst
    cp hello-1.0.0.tar.zst first.tar.zst
    rm hello-1.0.0.tar.zst
    assert "package again exits 0" "$VCPM" package --format tar.zst \
        --prefix "$pfx"
    assert_same "the package is byte-identical" first.tar.zst \
        hello-1.0.0.tar.zst
    assert "package zip exits 0" "$VCPM" package --format zip --prefix "$pfx"
    assert_file "the zip exists" hello-1.0.0.zip
    case_end
}

# docs/cli.md — "uninstall": removes what the receipt says it staged —
# and ONLY that. A file whose hash does not match the receipt is not
# provably vcpm's, so it is kept, with a warning.
ex_uninstall() {
    use_example uninstall || return
    local pfx="$WORK/uninstall/prefix"
    assert "install --prefix exits 0" "$VCPM" install --prefix "$pfx"
    assert "clean uninstall exits 0" "$VCPM" uninstall --prefix "$pfx"
    CHECKS=$((CHECKS + 1))
    local n
    n="$(find "$pfx" -type f 2>/dev/null | wc -l)"
    if [ "$n" -ne 0 ]; then
        _fail "a clean uninstall removes every file ($n remain)" ""
    fi
    # The tampered lane: a file that is not provably ours is kept.
    assert "re-install exits 0" "$VCPM" install --prefix "$pfx"
    printf 'tampered\n' >> "$pfx/share/hello/readme.txt"
    assert_err "a tampered file is kept, honestly" "hash mismatch" \
        "$VCPM" uninstall --prefix "$pfx"
    assert_file "the tampered file survives" "$pfx/share/hello/readme.txt"
    case_end
}

# docs/cli.md — "sbom": the bill of materials names every dependency and
# its declared license; the output is deterministic; the license gate
# fails on a denied license, naming the pair.
ex_sbom() {
    use_example sbom || return
    if ! command -v git >/dev/null 2>&1; then
        skip "sbom" "git not on PATH"
        return
    fi
    (
        cd libproj
        git init -q .
        git add -A
        git -c user.name=vcpm-examples -c user.email=ex@example.com \
            commit -qm v1
        git tag v1
    )
    cd consumer
    assert "install exits 0" "$VCPM" install
    assert_out "the sbom names the dep's declared license" \
        "GPL-3.0-or-later" "$VCPM" sbom
    "$VCPM" sbom > sbom.first.json
    assert "the sbom runs again" "$VCPM" sbom
    "$VCPM" sbom > sbom.second.json
    assert_same "the sbom is deterministic" sbom.first.json sbom.second.json
    assert "spdx format works" "$VCPM" sbom --format spdx --out bom.json
    assert_file "the spdx file exists" bom.json
    assert_err "the license gate fails on a denied license" \
        "license policy violation" "$VCPM" sbom --check-licenses
    assert_err "the gate names the violating pair" "gpllib" \
        "$VCPM" sbom --check-licenses
    cd ..
    case_end
}

# docs/cli.md — "export": the IR is the product; bundles render from it.
# No template in this repo — the example's bundle is the fixture. A
# missing bundle dies naming the search path; the IR is deterministic.
ex_export() {
    use_example export || return
    assert_err "export without a bundle dies naming the search path" \
        "template bundle found" "$VCPM" export vs2022 --out out1
    assert "export with a bundle exits 0" "$VCPM" export vs2022 --out out2 \
        --template-dir bundle
    assert_file "the rendered file exists" out2/exportdemo.ide
    assert_file "the IR rides along" out2/export-ir.json
    assert "export again exits 0" "$VCPM" export vs2022 --out out3 \
        --template-dir bundle
    assert_same "the IR is byte-identical" out2/export-ir.json \
        out3/export-ir.json
    case_end
}

# docs/cli.md — "config": machine-local settings resolve from env, then
# .vcpmrc, then the declared default. A required key with no source
# fails honestly. --non-interactive resolves and never writes.
ex_config() {
    use_example config || return
    assert_err "a required key with no source fails honestly" \
        'config key "vulkanSdk"' env -u VULKAN_SDK "$VCPM" config --check
    assert_out "the env wins" "(from env)" \
        env VULKAN_SDK="$ROOT" "$VCPM" config --check
    assert_out "the default resolves too" "(from default)" \
        env VULKAN_SDK="$ROOT" "$VCPM" config --check
    assert "non-interactive resolves without prompting" \
        env VULKAN_SDK="$ROOT" "$VCPM" config --non-interactive
    assert_nofile "nothing is written" .vcpmrc
    case_end
}

# docs/cli.md — "sdks": an external SDK found through env roots. No
# root: the failure names the env vars. Root set: headers and lib ride
# the declared subpaths and the app links. The fake SDK is compiled at
# runtime (a prebuilt .a is not portable).
ex_sdk() {
    use_example sdk || return
    local fcxx=gcc
    command -v "$fcxx" >/dev/null 2>&1 || fcxx=cc
    if ! command -v "$fcxx" >/dev/null 2>&1 || ! command -v ar >/dev/null 2>&1; then
        skip "sdk" "no C compiler or ar on PATH"
        return
    fi
    local root
    root="$(pwd)/sdkroot"
    mkdir -p sdkroot/lib
    "$fcxx" -c -o sdkroot/lib/mysdk.o sdkroot/src/mysdk.c
    ar rcs sdkroot/lib/libmysdk.a sdkroot/lib/mysdk.o
    cd project
    assert_err "no root: the failure names the env vars" \
        "MYSDK_ROOT, MYSDK_HOME" \
        env -u MYSDK_ROOT -u MYSDK_HOME "$VCPM" build
    assert "with the root set, build exits 0" \
        env MYSDK_ROOT="$root" "$VCPM" build
    assert_out "the SDK lib links and runs" "sdk 77" \
        env MYSDK_ROOT="$root" "$VCPM" run
    case_end
}

# docs/cli.md + docs/the-manifest.md — the cross axis: a toolchain file
# with a foreign triple; when-blocks fold per target os; outputs land
# under .build/<triple>/; cross tests skip without an emulator, and an
# emulator routes them. The toolchain names the host compiler — the
# example proves the plumbing, not a foreign link.
ex_cross() {
    use_example cross || return
    if ! command -v g++ >/dev/null 2>&1; then
        skip "cross" "g++ not on PATH (the toolchain fixture names it)"
        return
    fi
    cd project
    assert "the native build exits 0" "$VCPM" build
    assert_out "the native build folds the linux block" "platform: linux" \
        .build/bin/app
    assert "the cross build exits 0" "$VCPM" build --target ../toolchain.json
    assert_file "the cross binary lands under the triple" \
        .build/fake-win64/bin/app
    assert_out "the cross binary reports the windows block" \
        "platform: windows" .build/fake-win64/bin/app
    assert_out "cross tests skip without an emulator" \
        "[SKIPPED: cross-target without emulator]" \
        "$VCPM" test x --target ../toolchain.json
    assert_out "the emulator routes the cross test" "1 test binary passed" \
        "$VCPM" test x --target ../toolchain-emu.json
    cd ..
    case_end
}

# docs/cli.md + docs/the-manifest.md — "systemDependencies": the doctor
# measures host prerequisites and reports a missing one with its install
# suggestion. The dry-run oracle is vcpkg's own client, so this case
# needs VCPKG_ROOT; without it the skip is honest, not a pass.
ex_system_deps() {
    use_example system-deps || return
    if [ -z "${VCPKG_ROOT:-}" ]; then
        skip "system-deps" "VCPKG_ROOT not set (the dry-run oracle needs it)"
        return
    fi
    CHECKS=$((CHECKS + 1))
    local out code
    out="$("$VCPM" doctor 2>&1)"
    code=$?
    if [ "$code" -eq 0 ]; then
        _fail "doctor exits nonzero on a missing host package" "$out"
    elif [[ "$out" != *"ghostpkg"* || \
            "$out" != *"install: definitely-not-real-xyz"* ]]; then
        _fail "the report names the package and the install suggestion" "$out"
    fi
    case_end
}

# docs/cli.md — "--respect-env": ambient CC/CXX/CXXFLAGS are ignored by
# default (reproducible builds) and ride only with the flag. The marker
# define proves which world the compile saw.
ex_respect_env() {
    use_example respect-env || return
    assert "the plain build exits 0" "$VCPM" build
    assert_out "ambient CXXFLAGS are ignored without the flag" "marker off" \
        .build/bin/app
    rm -rf .build
    assert "with --respect-env the ambient CXXFLAGS ride" \
        env CXXFLAGS=-DMARKER_V1=1 "$VCPM" build --respect-env
    assert_out "the marker reaches the binary" "marker on" .build/bin/app
    rm -rf .build
    assert "without the flag the ambient flags still do not ride" \
        env CXXFLAGS=-DMARKER_V1=1 "$VCPM" build
    assert_out "marker off again" "marker off" .build/bin/app
    case_end
}

# --- run -------------------------------------------------------------------

ex_init_app
ex_init_lib
ex_init_refuses_overwrite
ex_init_gitignore_append
ex_scripts_and_test_forms
ex_manifest_complete_project
ex_custom_target_glsl
ex_plugin_glsl
ex_doctor
ex_compdb
ex_version_help
ex_probes
ex_exports_shared
ex_pch
ex_unity
ex_asm_nasm
ex_target_ordering
ex_profiles
ex_modules
ex_path_dep
ex_git_dep
ex_prebuilt
ex_lockfile_deterministic
ex_offline_vendor
ex_registry_git
ex_path_dep_cmake
ex_install_prefix
ex_package
ex_uninstall
ex_sbom
ex_export
ex_config
ex_sdk
ex_cross
ex_system_deps
ex_respect_env

printf '\n%d case(s) passed, %d failed, %d skipped (%d checks, %d failures)\n' \
    "$CASES_PASSED" "$CASES_FAILED" "$CASES_SKIPPED" "$CHECKS" "$FAILURES"
[ "$FAILURES" -eq 0 ] && [ "$CASES_FAILED" -eq 0 ]
