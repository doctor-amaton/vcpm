#!/usr/bin/env bash
# examples/run.sh — every documented example, run for real.
#
# Each case builds a real project with the real vcpm binary and asserts
# the observable result the docs promise: exit codes, file contents,
# program output. A case passes only if the promise held on this machine.
# Where the machine cannot prove a promise (a missing tool, no vcpkg
# root, no package manager), the case reports an honest SKIP with the
# reason. A skip is never a fake pass.
#
# usage: examples/run.sh [vcpm-path] [glsl-plugin-path]
#        defaults: <repo>/build/vcpm and <repo>/build/vcpm-plugin-glsl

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
# guide it proves.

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
# vcpm just appends the two lines it needs."
ex_init_gitignore_append() {
    run_case "init-gitignore-append"
    printf 'node_modules/\nmy-own-line\n' > .gitignore
    assert "init --app exits 0" "$VCPM" init --app
    assert_contains_file "pre-existing content kept: node_modules/" \
        .gitignore "node_modules/"
    assert_contains_file "pre-existing content kept: my-own-line" \
        .gitignore "my-own-line"
    assert_contains_file ".build/ appended" .gitignore ".build/"
    assert_contains_file ".dependencies/ appended" .gitignore ".dependencies/"
    case_end
}

# docs/cli.md — "Testing": vcpm test <pattern> filters by stem;
# vcpm test <file> runs a different manifest; vcpm run <name> runs any
# declared script.
ex_scripts_and_test_forms() {
    run_case "scripts-and-test-forms"
    assert "init exits 0" "$VCPM" init --app
    cat > tests/test_math.cpp <<'EOF'
#include <cstdio>
int main() { std::printf("math ok\n"); return 0; }
EOF
    cat > vcpm.json <<'EOF'
{
  "name": "app",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "app": { "type": "app", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"] }
  },
  "scripts": {
    "start": ".build/bin/app",
    "test": ".build/bin/test_smoke",
    "greet": "echo hello-from-greet"
  }
}
EOF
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
    run_case "manifest-complete-project"
    mkdir -p src/math include/mathlib tests shaders
    cat > vcpm.json <<'EOF'
{
  "name": "hello",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "hello": {
      "type": "app",
      "src": ["src/*.cpp"],
      "deps": ["mathlib"]
    },
    "mathlib": {
      "type": "lib",
      "src": ["src/math/*.cpp"],
      "publicIncludeDirs": ["include"]
    },
    "tests": {
      "type": "test",
      "src": ["tests/*.cpp"],
      "deps": ["mathlib"]
    }
  },
  "deps": { "fmt": "^10.0.0" },
  "scripts": {
    "start": ".build/bin/hello",
    "test": ".build/bin/test_runner"
  }
}
EOF
    cat > include/mathlib/math.h <<'EOF'
#pragma once
int math_add(int a, int b);
EOF
    cat > src/math/math.cpp <<'EOF'
#include "mathlib/math.h"
int math_add(int a, int b) { return a + b; }
EOF
    cat > src/main.cpp <<'EOF'
#include <cstdio>
#include "mathlib/math.h"
int main() { std::printf("1+2=%d\n", math_add(1, 2)); return 0; }
EOF
    cat > tests/test_runner.cpp <<'EOF'
#include <cstdio>
#include "mathlib/math.h"
int main() {
    std::printf("math ok\n");
    return math_add(1, 2) == 3 ? 0 : 1;
}
EOF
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
    run_case "custom-target-glsl"
    if ! command -v glslangValidator >/dev/null 2>&1; then
        skip "custom-target-glsl" "glslangValidator not on PATH"
        return
    fi
    cat > vcpm.json <<'EOF'
{
  "name": "shaders",
  "targets": {
    "shaders": {
      "type": "custom",
      "cmd": "glslangValidator -V {{in}} -o {{out}}",
      "inputs": ["shaders/*.vert", "shaders/*.frag"],
      "outputs": ["generated/{{stem}}.spv"]
    }
  }
}
EOF
    mkdir -p shaders
    cat > shaders/tri.vert <<'EOF'
#version 450
void main() { gl_Position = vec4(0.0); }
EOF
    cat > shaders/ui.frag <<'EOF'
#version 450
layout(location = 0) out vec4 color;
void main() { color = vec4(1.0); }
EOF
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
    run_case "plugin-glsl"
    if ! command -v glslangValidator >/dev/null 2>&1; then
        skip "plugin-glsl" "glslangValidator not on PATH"
        return
    fi
    if ! command -v vcpm-plugin-glsl >/dev/null 2>&1; then
        skip "plugin-glsl" "vcpm-plugin-glsl not on PATH"
        return
    fi
    mkdir -p shaders
    cat > shaders/tri.vert <<'EOF'
#version 450
void main() { gl_Position = vec4(0.0); }
EOF
    cat > shaders/ui.frag <<'EOF'
#version 450
layout(location = 0) out vec4 color;
void main() { color = vec4(1.0); }
EOF
    cat > vcpm.json <<'EOF'
{
  "name": "plugdemo",
  "plugins": ["glsl"],
  "targets": {
    "shaders": {
      "type": "glsl",
      "src": ["shaders/tri.vert", "shaders/ui.frag"],
      "outDir": ".build/shaders"
    }
  }
}
EOF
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
    run_case "doctor"
    if [ -z "${VCPKG_ROOT:-}" ]; then
        skip "doctor" "VCPKG_ROOT not set (the dry-run oracle needs it)"
        return
    fi
    assert "init exits 0" "$VCPM" init --app
    assert_out "doctor reports the package manager" "package manager" \
        "$VCPM" doctor
    case_end
}

# docs/ides.md + docs/cli.md — "vcpm compdb writes
# .build/compile_commands.json ... --link places a root-relative symlink."
ex_compdb() {
    run_case "compdb"
    assert "init exits 0" "$VCPM" init --app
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

printf '\n%d case(s) passed, %d failed, %d skipped (%d checks, %d failures)\n' \
    "$CASES_PASSED" "$CASES_FAILED" "$CASES_SKIPPED" "$CHECKS" "$FAILURES"
[ "$FAILURES" -eq 0 ] && [ "$CASES_FAILED" -eq 0 ]