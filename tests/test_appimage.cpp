// tests/test_appimage.cpp — the AppImage export (V2.4, the "ship today" win).
//
// `vcpm package --format appimage [--prefix <dir>]` stages an AppDir and
// bundles the app AND its runtime shared deps, then finalizes the .AppImage
// with appimagetool WHEN PRESENT; it degrades to a plain AppDir with
// instructions when absent (the probe law — appimagetool decides).
//
// The AppDir layout (the freedesktop AppImage spec):
//   <name>.AppDir/
//     usr/bin/<app>      the staged app binary (executable)
//     usr/lib/           the project's shared libs, bundled (self-contained)
//     <name>.desktop     the desktop entry
//     AppRun             the launcher (LD_LIBRARY_PATH -> usr/lib, exec app)
//     .DirIcon           the icon (when the project ships one)
//
// THE SELF-CONTAINED LAW (the exit gate): the AppDir's app RUNS from any
// cwd, WITHOUT the source tree — the proof that "vcpm ships a working Linux
// app." Magic numbers are evidence: every literal below is a claim.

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

// A minimal, valid 1x1 transparent PNG — the icon fixture's bytes. Written as
// a byte vector so the test carries a REAL image, not a text stand-in (the
// honor law: .DirIcon is an image, and the bundler copies what it is given).
static std::string minimal_png() {
    static const unsigned char k_png[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00,
        0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89,
        0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x62,
        0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4,
        0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60,
        0x82};
    return std::string(reinterpret_cast<const char*>(k_png), sizeof k_png);
}

// ---------------------------------------------------------------------------
// 1. THE APPDIR, STAGED — a plain app packages into a runnable AppDir
// ---------------------------------------------------------------------------

static void test_appimage_stages_appdir() {
    const std::string root = "/tmp/vcpm-v24-appimage";
    const std::string prefix = root + "/prefix";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_PREFIX"); // hermetic — the flag is the intent

    // The fixture: an app + an install block. install --prefix stages the
    // tree (build + copy + receipt); package --format appimage bundles it.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "shipapp",
  "version": "2.1.0",
  "std": "c++20",
  "targets": { "shipapp": { "type": "app", "src": ["src/main.cpp"] } },
  "install": { "targets": ["shipapp"] }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
int main() { std::printf("shipapp flies\n"); return 0; }
)CPP");

    // The stage: install --prefix builds + stages + writes the receipt.
    const auto i = run("cd '" + root + "' && '" + g_vcpm +
                       "' install --prefix '" + prefix + "'");
    CHECK_MSG(i.code == 0 &&
                  fs::exists(prefix + "/share/shipapp/.vcpm-receipt.json"),
              "the stage lands the receipt — got: " + trim(i.out));

    // The package: --format appimage stages the AppDir.
    const auto p = run("cd '" + root + "' && '" + g_vcpm +
                       "' package --format appimage --prefix '" + prefix + "'");
    CHECK_MSG(p.code == 0,
              "vcpm package --format appimage exits 0 — got: " + trim(p.out));

    const std::string appdir = root + "/shipapp.AppDir";
    CHECK_MSG(fs::exists(appdir), "the AppDir is staged — got: " + trim(p.out));

    // THE APPDIR LAYOUT: usr/bin/<app>, usr/lib/, <name>.desktop, AppRun.
    CHECK_MSG(fs::exists(appdir + "/usr/bin/shipapp"),
              "the AppDir carries usr/bin/shipapp");
    CHECK_MSG(fs::exists(appdir + "/usr/lib"),
              "the AppDir carries usr/lib/");
    CHECK_MSG(fs::exists(appdir + "/shipapp.desktop"),
              "the AppDir carries the desktop entry");
    CHECK_MSG(fs::exists(appdir + "/AppRun"),
              "the AppDir carries AppRun");

    // THE DEGRADE (probe-gated): appimagetool absent -> a plain AppDir with
    // instructions; present -> the .AppImage is finalized.
    const bool has_tool = run("command -v appimagetool").code == 0;
    if (!has_tool) {
        CHECK_MSG(contains(p.out, "appimagetool"),
                  "the degrade note names appimagetool — got: " + trim(p.out));
        CHECK_MSG(contains(p.out, "AppDir"),
                  "the degrade note names the AppDir — got: " + trim(p.out));
    } else {
        CHECK_MSG(fs::exists(root + "/shipapp-2.1.0.AppImage") ||
                      fs::exists(root + "/shipapp.AppImage"),
                  "with appimagetool, the .AppImage is produced — got: " +
                      trim(p.out));
    }

    // THE SELF-CONTAINED LAW: the app runs from the AppDir, from any cwd,
    // WITHOUT the source tree (the exit gate's proof).
    const auto r = run("cd / && '" + appdir + "/AppRun'");
    CHECK_MSG(r.code == 0 && contains(r.out, "shipapp flies"),
              "the AppDir's app runs self-contained — got: " + trim(r.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 2. THE BUNDLE — the project's shared lib rides usr/lib, the app runs on it
// ---------------------------------------------------------------------------

static void test_appimage_bundles_shared_libs() {
    const std::string root = "/tmp/vcpm-v24-appimage-lib";
    const std::string prefix = root + "/prefix";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_PREFIX");

    // The fixture: a versioned shared lib + an app that consumes it (the
    // in-project lib channel: "deps": ["mathlib"]). install stages both.
    write_file(root + "/vcpm.json", R"JSON({
  "name": "libship",
  "version": "1.0.0",
  "std": "c++20",
  "targets": {
    "mathlib": {
      "type": "lib",
      "src": ["src/mathlib/add.cpp"],
      "publicIncludeDirs": ["src/mathlib"],
      "linkage": "shared",
      "sharedVersion": "1.2.3"
    },
    "demoapp": {
      "type": "app",
      "src": ["src/main.cpp"],
      "deps": ["mathlib"]
    }
  },
  "install": { "targets": ["demoapp", "mathlib"] }
})JSON");
    write_file(root + "/src/mathlib/add.hpp",
               "#pragma once\nint add(int, int);\n");
    write_file(root + "/src/mathlib/add.cpp",
               "#include \"add.hpp\"\nint add(int a, int b) { return a + b; }\n");
    write_file(root + "/src/main.cpp", R"CPP(#include "add.hpp"
#include <cstdio>
int main() { std::printf("demoapp: add(2,3)=%d\n", add(2, 3)); return 0; }
)CPP");

    const auto i = run("cd '" + root + "' && '" + g_vcpm +
                       "' install --prefix '" + prefix + "'");
    CHECK_MSG(i.code == 0, "the stage succeeds — got: " + trim(i.out));

    const auto p = run("cd '" + root + "' && '" + g_vcpm +
                       "' package --format appimage --prefix '" + prefix + "'");
    CHECK_MSG(p.code == 0,
              "vcpm package --format appimage exits 0 — got: " + trim(p.out));

    const std::string appdir = root + "/libship.AppDir";

    // THE BUNDLE: the project's shared lib rides usr/lib, under the soname
    // the app actually NEEDs (libmathlib.so.1 — the major of 1.2.3).
    CHECK_MSG(fs::exists(appdir + "/usr/lib/libmathlib.so.1"),
              "usr/lib carries libmathlib.so.1 (the soname the app NEEDs)");

    // THE SELF-CONTAINED LAW: the app runs via AppRun (LD_LIBRARY_PATH ->
    // usr/lib), WITHOUT the source tree, on the BUNDLED lib.
    const auto r = run("cd / && '" + appdir + "/AppRun'");
    CHECK_MSG(r.code == 0 && contains(r.out, "add(2,3)=5"),
              "the AppDir's app runs self-contained on the bundled lib — got: " +
                  trim(r.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 3. THE ICON — a shipped icon becomes .DirIcon
// ---------------------------------------------------------------------------

static void test_appimage_dir_icon() {
    const std::string root = "/tmp/vcpm-v24-appimage-icon";
    const std::string prefix = root + "/prefix";
    fs::remove_all(root);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_PREFIX");

    // The fixture: an app + an icon asset (installed under share/).
    write_file(root + "/vcpm.json", R"JSON({
  "name": "iconapp",
  "version": "1.0.0",
  "std": "c++20",
  "targets": { "iconapp": { "type": "app", "src": ["src/main.cpp"] } },
  "install": {
    "targets": ["iconapp"],
    "assets": [ { "from": "icon.png", "to": "share/icons" } ]
  }
})JSON");
    write_file(root + "/src/main.cpp", R"CPP(#include <cstdio>
int main() { std::printf("iconapp runs\n"); return 0; }
)CPP");
    {
        fs::create_directories(root + "/share");
        std::ofstream out(root + "/icon.png", std::ios::binary);
        out << minimal_png();
    }

    const auto i = run("cd '" + root + "' && '" + g_vcpm +
                       "' install --prefix '" + prefix + "'");
    CHECK_MSG(i.code == 0, "the stage succeeds — got: " + trim(i.out));

    const auto p = run("cd '" + root + "' && '" + g_vcpm +
                       "' package --format appimage --prefix '" + prefix + "'");
    CHECK_MSG(p.code == 0,
              "vcpm package --format appimage exits 0 — got: " + trim(p.out));

    // THE ICON LAW: the shipped icon becomes the AppDir's .DirIcon.
    CHECK_MSG(fs::exists(root + "/iconapp.AppDir/.DirIcon"),
              "the shipped icon becomes .DirIcon — got: " + trim(p.out));

    fs::remove_all(root);
}

// ---------------------------------------------------------------------------
// 4. THE CLOSED SET GROWS — appimage joins; an unknown format still dies
// ---------------------------------------------------------------------------

static void test_appimage_closed_set_grows() {
    const std::string root = "/tmp/vcpm-v24-appimage-set";
    fs::remove_all(root);
    fs::create_directories(root);
    unsetenv("VCPM_TARGET");
    unsetenv("VCPM_PREFIX");

    // The closed set now carries appimage; an unknown format dies naming the
    // FULL set (no mystery flag). The format check precedes the prefix
    // check, so no staged tree is needed.
    const auto bad = run("cd '" + root + "' && '" + g_vcpm +
                         "' package --format tar.gz");
    CHECK_MSG(bad.code != 0 && contains(bad.out, "tar.zst") &&
                  contains(bad.out, "zip") && contains(bad.out, "appimage"),
              "the unknown-format death names the full closed set — got: " +
                  trim(bad.out));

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
    test_appimage_stages_appdir();
    test_appimage_bundles_shared_libs();
    test_appimage_dir_icon();
    test_appimage_closed_set_grows();
    return harness::summary("test_appimage");
}