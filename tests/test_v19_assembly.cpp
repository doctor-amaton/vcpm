// tests/test_v19_assembly.cpp — V19: first-class assembly support.
//
// THE GAS CHANNELS (V19-R1): a target's sources classify by extension into
// dedicated channels — `.s` (pure GAS) rides rule `as` (the C++ driver's
// `-x assembler`; NO preprocessor, so NO -I/-D and NO depfile — the
// assembler reads no included files), `.S` (preprocessed GAS) rides rule
// `as_cpp` (`-x assembler-with-cpp`: the V15 generated config + the
// project's -I/-D ride, and the depfile invariant is baked in — -MMD -MF,
// deps = gcc — so #include edits trigger incremental REASSEMBLY).
// `asmFlags` ride the asm edges (pure: alone; preprocessed: after the
// -I/-D world). The interactions die honestly at generation time: msvc has
// no GAS, unity batches C++ TUs, a modules target is depfile-free, and the
// .asm channel (nasm) is not yet wired (V19-R2 lands it).
//
// THE COMPEDB HYGIENE IS STRUCTURAL: V11's DB is born via
// `ninja -t compdb cxx` — an exact rule-name filter. as/as_cpp edges never
// enter compile_commands.json (pinned, not hoped): clangd never chokes on
// a non-C-driver invocation.
//
// THE NASM CHANNEL (V19-R2): `.asm` rides rule `nasm` — the probed nasm,
// `-f $nasm_format` per edge (the target's "nasmFormat" override wins; the
// ACTIVE triple infers the fallback: x86_64+linux → elf64, +windows →
// win64, +apple → macho64; i*86 → win32/elf32). The depfile is nasm's OWN
// (-MD: Makefile format, %include tracked). The probe law: any .asm source
// demands nasm on PATH; a failing nasm dies through ninja with its words.
//
// The fixture is x86_64 AT&T syntax — the ladder's home; other architectures
// skip honestly. Magic numbers are evidence: every literal below is a claim.

#include "harness.hpp"

#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])

struct proc_result {
    int code;
    std::string out; // stdout+stderr merged
};

static proc_result run(const std::string& cmdline) {
    std::string full = cmdline + " 2>&1";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return {-1, "<popen failed>"};
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    // pclose RETURNS the wait status — the ECHILD trap stays dead here.
    int st = pclose(p);
    int code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    return {code, out};
}

static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

static bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

static void write_file(const std::string& path, const std::string& content) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
}

// ---------------------------------------------------------------------------
// 1. THE GAS CHANNELS — .s and .S, classified, depfile-tracked, linked
// ---------------------------------------------------------------------------

static void test_gas_channels() {
    // The architecture guard: the fixture is x86_64 AT&T (the ladder's
    // home); a foreign arch skips honestly, never fails falsely.
    if (trim(run("uname -m").out) != "x86_64") {
        std::printf("SKIP test_gas_channels: fixture is x86_64 AT&T syntax\n");
        return;
    }
    const std::string root = "/tmp/vcpm-v19-gas";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET"); // hermetic

    // The fixture: a C++ app mixing BOTH asm channels with the V15 probes
    // channel — fast_add.S consumes the generated vcpm_config.h (the probe
    // verdict flows INTO assembly) and a local .inc header (the depfile's
    // prey). pure.s is pure GAS: no preprocessor, no includes.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "fastmath",
  "std": "c++20",
  "probes": {
    "header": "vcpm_config.h",
    "checks": [
      { "define": "HAVE_SYS_EPOLL_H", "hasHeader": "sys/epoll.h" }
    ]
  },
  "targets": {
    "app": {
      "type": "app",
      "src": ["src/*.cpp", "src/*.S", "src/*.s"],
      "asmFlags": ["-Wa,--noexecstack"]
    }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
extern "C" int fast_add();
extern "C" int pure_val();
int main() {
    std::printf("fast_add=%d pure=%d\n", fast_add(), pure_val());
    return 0;
}
)CPP");
    // The .inc header: the depfile's prey (t4 edits it).
    write_file(root + "/src/fast_add.inc", "#define ADDEND 40\n");
    // Preprocessed GAS: the probe's verdict + the .inc macro, both consumed.
    write_file(root + "/src/fast_add.S", R"ASM(#include <vcpm_config.h>
#include "fast_add.inc"
    .text
    .globl fast_add
    .type fast_add, @function
fast_add:
#ifdef HAVE_SYS_EPOLL_H
    mov $ADDEND, %eax
#else
    mov $0, %eax
#endif
    ret
)ASM");
    // Pure GAS: no preprocessor, nothing to include, nothing to track.
    write_file(root + "/src/pure.s", R"ASM(    .text
    .globl pure_val
    .type pure_val, @function
pure_val:
    mov $7, %eax
    ret
)ASM");

    // t1: the build succeeds — both channels compile, link, and run.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the GAS build succeeds — got: " + trim(b.out));

    // t2: the graph carries BOTH rules (the classification law — the exact
    // rule names, newline-terminated: "rule as" is not "rule as_cpp").
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "rule as\n") &&
                  contains(graph, "rule as_cpp\n") &&
                  contains(graph, "-x assembler-with-cpp") &&
                  contains(graph, "-MMD -MF"),
              "the graph carries both GAS rules + the as_cpp depfile");

    // t3: the binary runs — the probe verdict flows through the .S (epoll
    // present → ADDEND path), the .inc macro lands, pure.s links.
    const auto r = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "fast_add=40 pure=7"),
              "the GAS binary runs — got: " + trim(r.out));

    // t4: INCREMENTAL REASSEMBLY — editing the .inc header rebuilds the .S
    // edge (the depfile law, end to end): the new value flows into the
    // binary. This is the whole point of the as_cpp depfile.
    write_file(root + "/src/fast_add.inc", "#define ADDEND 41\n");
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    const auto r2 = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(b2.code == 0 && contains(r2.out, "fast_add=41"),
              "the .inc edit triggers reassembly — got: " + trim(r2.out));

    // t5: THE COMPEDB HYGIENE — compile_commands.json exists (the C++ edge
    // is in it) but carries NO assembler invocations (the rule-name filter
    // is structural: clangd never sees a non-C-driver command).
    std::ifstream db(root + "/.build/compile_commands.json");
    const std::string dbtext((std::istreambuf_iterator<char>(db)),
                             std::istreambuf_iterator<char>());
    CHECK_MSG(!dbtext.empty() && contains(dbtext, "main.cpp") &&
                  !contains(dbtext, "assembler"),
              "the compdb carries C++ edges but no asm edges");

    // t6: asmFlags ride the asm edges (the manifest's own words).
    CHECK_MSG(contains(graph, "--noexecstack"),
              "the graph carries the declared asmFlags");

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 2. THE HONEST DEATHS — every interaction names itself
// ---------------------------------------------------------------------------

static void test_gas_honest_deaths() {
    const std::string root = "/tmp/vcpm-v19-deaths";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");

    // (a) unity + asm source dies honestly (unity batches C++ TUs; an asm
    // source is not one). [The .asm death of R1 is RETIRED at R2: the nasm
    // channel is wired — test_nasm_channel pins it positively.]
    write_file(root + "/unity/vcpm.json", R"JSON({
  "name": "unitydeath",
  "std": "c++20",
  "targets": {
    "app": { "type": "app", "src": ["src/*.s"], "unity": 2 }
  }
})JSON");
    write_file(root + "/unity/src/pure.s", "    .text\n");
    const auto b = run("cd '" + root + "/unity' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code != 0 && contains(b.out, "unity batching"),
              "unity + asm dies honestly — got: " + trim(b.out));

    // (b) asmFlags on a custom target dies at PARSE (the compile channels
    // mean nothing there — the custom exclusion list's own law).
    write_file(root + "/custom/vcpm.json", R"JSON({
  "name": "customdeath",
  "std": "c++20",
  "targets": {
    "gen": { "type": "custom", "cmd": "true {{in}} {{out}}",
             "inputs": ["in.txt"], "outputs": ["out.txt"],
             "asmFlags": ["-Wa,--noexecstack"] }
  }
})JSON");
    const auto c = run("cd '" + root + "/custom' && '" + g_vcpm +
                       "' build");
    CHECK_MSG(c.code != 0 && contains(c.out, "asmFlags"),
              "asmFlags on a custom target dies at parse — got: " +
                  trim(c.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 3. THE NASM CHANNEL — .asm, Intel syntax, triple-inferred format (R2)
// ---------------------------------------------------------------------------
//
// `.asm` rides rule `nasm`: the probed nasm, `-f $nasm_format` per edge
// (the target's "nasmFormat" override wins; the ACTIVE triple's inferred
// format is the fallback — x86_64+linux → elf64, +windows → win64,
// +apple → macho64; i*86 → win32/elf32; non-x86 → the honest death unless
// an override rescues it). The depfile is nasm's OWN (-MD: Makefile
// format, %include tracked — incremental reassembly pinned end to end).
// The probe law: any .asm source demands nasm on PATH (have_command
// decides; absent dies honestly naming the tool). A present-but-failing
// nasm dies through ninja with its own words (the failure channel).

static void test_nasm_channel() {
    // The probe gate of the TEST ITSELF: nasm decides (the same law the
    // bridge rides — a box without nasm cannot pin this rung).
    if (run("command -v nasm").code != 0) {
        std::printf("SKIP test_nasm_channel: nasm not on PATH\n");
        return;
    }
    if (trim(run("uname -m").out) != "x86_64") {
        std::printf("SKIP test_nasm_channel: fixture is x86_64\n");
        return;
    }
    const std::string root = "/tmp/vcpm-v19-nasm";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");

    // The fixture: Intel-syntax assembly with a %include (the depfile's
    // prey) + the C++ caller.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "simdmath",
  "std": "c++20",
  "targets": {
    "app": { "type": "app", "src": ["src/*.cpp", "src/*.asm"] }
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
extern "C" int nasm_val();
int main() { std::printf("nasm=%d\n", nasm_val()); return 0; }
)CPP");
    write_file(root + "/src/consts.inc", "%define ADDVAL 99\n");
    write_file(root + "/src/simd.asm", R"ASM(section .text
global nasm_val
nasm_val:
%include "consts.inc"
    mov eax, ADDVAL
    ret
)ASM");

    // t1: the build succeeds — the nasm channel compiles, links, runs.
    const auto b = run("cd '" + root + "' && '" + g_vcpm + "' build");
    CHECK_MSG(b.code == 0,
              "the nasm build succeeds — got: " + trim(b.out));

    // t2: the graph carries the rule + the INFERRED format (the host
    // triple x86_64-pc-linux-gnu → elf64; the per-edge variable).
    std::ifstream nin(root + "/.build/build.ninja");
    const std::string graph((std::istreambuf_iterator<char>(nin)),
                            std::istreambuf_iterator<char>());
    CHECK_MSG(contains(graph, "rule nasm\n") &&
                  contains(graph, "nasm_format = elf64"),
              "the graph carries rule nasm + the inferred elf64");

    // t3: the binary runs — the Intel object linked into the C++ world.
    const auto r = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(r.code == 0 && contains(r.out, "nasm=99"),
              "the nasm binary runs — got: " + trim(r.out));

    // t4: INCREMENTAL REASSEMBLY — editing the %include'd .inc flows the
    // new value into the binary (nasm's -MD depfile tracks it).
    write_file(root + "/src/consts.inc", "%define ADDVAL 100\n");
    const auto b2 = run("cd '" + root + "' && '" + g_vcpm + "' build");
    const auto r2 = run("'" + root + "/.build/bin/app'");
    CHECK_MSG(b2.code == 0 && contains(r2.out, "nasm=100"),
              "the .inc edit triggers reassembly — got: " + trim(r2.out));

    // t5: THE OVERRIDE — "nasmFormat" wins over the inference (the graph
    // carries the declared format; the build itself is not pinned — a
    // win64 object cannot link on linux, and that is nasm's own truth).
    write_file(root + "/ovr/vcpm.json", R"JSON({
  "name": "ovrmath",
  "std": "c++20",
  "targets": {
    "app": { "type": "app", "src": ["src/*.asm"],
             "nasmFormat": "win64" }
  }
})JSON");
    write_file(root + "/ovr/src/simd.asm",
               "section .text\nglobal nasm_val\nnasm_val:\n"
               "    mov eax, 1\n    ret\n");
    run("cd '" + root + "/ovr' && '" + g_vcpm + "' build"); // graph births
    std::ifstream onin(root + "/ovr/.build/build.ninja");
    const std::string ograph((std::istreambuf_iterator<char>(onin)),
                             std::istreambuf_iterator<char>());
    CHECK_MSG(contains(ograph, "nasm_format = win64"),
              "the nasmFormat override rides the edge");

    // t6: A FAILING NASM dies through ninja with its own words (the
    // failure channel — the recorded shim at PATH head).
    write_file(root + "/shim/nasm",
               "#!/bin/sh\necho 'shim: nasm dies'\nexit 1\n");
    std::system(("chmod +x '" + root + "/shim/nasm'").c_str());
    write_file(root + "/shimdep/vcpm.json", R"JSON({
  "name": "shimmath",
  "std": "c++20",
  "targets": {
    "app": { "type": "app", "src": ["src/*.asm"] }
  }
})JSON");
    write_file(root + "/shimdep/src/simd.asm",
               "section .text\nglobal nasm_val\nnasm_val:\n"
               "    mov eax, 1\n    ret\n");
    const auto s = run("cd '" + root + "/shimdep' && PATH='" + root +
                       "/shim':$PATH '" + g_vcpm + "' build");
    CHECK_MSG(s.code != 0 && contains(s.out, "shim: nasm dies"),
              "a failing nasm dies with its own words — got: " +
                  trim(s.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc > 1) {
        // Canonicalize once, here, so every run() sees an absolute path —
        // the fixtures cd into /tmp roots; a relative argv[1] would die
        // there (house idiom).
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    test_gas_channels();
    test_gas_honest_deaths();
    test_nasm_channel();
    return harness::summary("test_v19_assembly");
}