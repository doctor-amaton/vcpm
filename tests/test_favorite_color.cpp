// tests/test_favorite_color.cpp — the favoriteColor easter egg: the ONE
// manifest member whose product value is whimsy, added just for fun —
// sprawl-law exempt BY NAME, not by drift.
//
// The laws pinned here:
//
//   1. SCHEMA: favoriteColor is an optional top-level string. Absent = legal
//      (the majority of projects stay colorless). Present-but-not-a-string and
//      present-but-empty die at parse with a precise diagnostic naming the
//      field (the closed-schema law, applied to whimsy).
//   2. THE VICTORY LAP: `vcpm test <pattern>` grows a success line —
//      "vcpm: N test binaries passed" — that wears the favorite color on a
//      real TTY. THE TTY GATE LAW: piped output NEVER carries escape bytes
//      (the 3300+ checks ride pipes; byte-identity is sacred).
//   3. `vcpm colors`: the hidden verb — the known palette printed in ANSI,
//      the project's favorite spotlighted. Total: no manifest, no favorite,
//      or an unknown color never kills the rainbow (honest notes instead).
//   4. THE LOOKUP IS CASE-INSENSITIVE: "RED", "red" and "ReD" are one color.
//
// The documentation keeps its question marks ON PURPOSE ("used in ? and also
// ?" — let people wonder).

#include "vcpm/manifest.hpp"
#include "harness.hpp"

#include <sys/stat.h>
#include <sys/wait.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// globals & helpers (the house idiom: harness macros, popen capture, mkdtemp)
// ---------------------------------------------------------------------------

static std::string g_vcpm = "build/vcpm"; // path to the CLI under test (argv[1])
static std::string g_tmp;                 // per-run fixture dir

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
    int status = pclose(p);
    int code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    return {code, out};
}

static void write_file(const std::string& path, const std::string& contents) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static std::string make_tmpdir() {
    char tmpl[] = "/tmp/vcpm-favcolor-XXXXXX";
    char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    return d ? std::string(d) : std::string();
}

// Does ANY line of `hay` contain both needles? (The spotlight law's oracle:
// the marker must ride the favorite's own palette line.)
static bool line_with_both(const std::string& hay, const std::string& a,
                           const std::string& b) {
    size_t pos = 0;
    while (pos <= hay.size()) {
        size_t nl = hay.find('\n', pos);
        const std::string line =
            hay.substr(pos, nl == std::string::npos ? std::string::npos
                                                    : nl - pos);
        if (line.find(a) != std::string::npos &&
            line.find(b) != std::string::npos)
            return true;
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 1. THE SCHEMA — in-process parse (the idiom: validate() is the
// oracle; no subprocess needed for a parse law)
// ---------------------------------------------------------------------------

static void test_favorite_color_parses() {
    const std::string json = R"JSON({
      "name": "rainbow",
      "favoriteColor": "chartreuse"
    })JSON";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK_MSG(vr.ok, "favoriteColor must parse: " +
                         (vr.errors.empty() ? std::string("<no errors>")
                                            : vr.errors[0].message));
    // Extraction is pinned END-TO-END (no member reference — the suite must
    // compile against the pre-egg binary for an honest CHECK-level RED):
    // the colors spotlight and the TTY tint only light up if the parsed
    // value actually reaches the model AND the display lanes.
}

static void test_favorite_color_absent_is_fine() {
    const std::string json = R"JSON({
      "name": "colorless"
    })JSON";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK_MSG(vr.ok, "an absent favoriteColor is legal (the majority of "
                     "projects stay colorless)");
}

static void test_favorite_color_type_dies() {
    const std::string json = R"JSON({
      "name": "rainbow",
      "favoriteColor": 42
    })JSON";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK_MSG(!vr.ok, "a non-string favoriteColor must die at parse");
    bool named = false;
    for (const auto& e : vr.errors)
        if (e.message.find("favoriteColor") != std::string::npos &&
            e.message.find("must be a non-empty string") != std::string::npos)
            named = true;
    CHECK_MSG(named, "the diagnostic must name the field AND the law");
}

static void test_favorite_color_empty_dies() {
    const std::string json = R"JSON({
      "name": "rainbow",
      "favoriteColor": ""
    })JSON";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK_MSG(!vr.ok, "an empty favoriteColor must die (a colorless color is "
                      "a lie the schema refuses)");
    bool named = false;
    for (const auto& e : vr.errors)
        if (e.message.find("must be a non-empty string") != std::string::npos)
            named = true;
    CHECK_MSG(named, "the diagnostic names the law");
}

static void test_favorite_color_bool_dies() {
    const std::string json = R"JSON({
      "name": "rainbow",
      "favoriteColor": true
    })JSON";
    auto vr = vcpm::manifest::validate(json, "vcpm.json");
    CHECK_MSG(!vr.ok, "a bool favoriteColor must die (whimsy is still typed)");
}

// ---------------------------------------------------------------------------
// 2. THE VICTORY LAP — `vcpm test <pattern>` grows a success line
// ---------------------------------------------------------------------------

// A real fixture: one passing test target, real compile, real run.
static std::string make_test_fixture(const std::string& tag,
                                     const std::string& color_member) {
    const std::string root = g_tmp + "/" + tag;
    std::string manifest = R"JSON({
      "name": "f",
      "targets": {
        "smoke": { "type": "test", "src": ["tests/smoke.cpp"] }
      }
    })JSON";
    if (!color_member.empty()) {
        // Inject favoriteColor right after the name (the JSON is a fixture,
        // not a product surface — string surgery is honest here). The member
        // arrives WITH its trailing comma; the newline indent is the surgery.
        const std::string at = "\"targets\"";
        const size_t p = manifest.find(at);
        CHECK(p != std::string::npos);
        manifest = manifest.substr(0, p) + color_member + "\n      " +
                   manifest.substr(p);
    }
    write_file(root + "/vcpm.json", manifest);
    write_file(root + "/tests/smoke.cpp",
               "#include <cstdio>\n"
               "int main() { std::printf(\"smoke ok\\n\"); return 0; }\n");
    return root;
}

static void test_victory_lap_exists_and_is_tty_gated() {
    const std::string root =
        make_test_fixture("lap-color", "\"favoriteColor\": \"red\",");
    const auto r = run("cd " + root + " && " + g_vcpm + " test smoke");
    CHECK_MSG(r.code == 0, "vcpm test must succeed: " + r.out);
    CHECK_MSG(r.out.find("passed") != std::string::npos,
              "the victory lap must announce the passing binaries: " + r.out);
    // THE TTY GATE LAW: this is a PIPE. No escape bytes may ride it — the
    // byte-identity is sacred, and tint is for real terminals only.
    CHECK_MSG(r.out.find("\x1b[") == std::string::npos,
              "piped output must carry ZERO escape bytes: " + r.out);
}

static void test_victory_lap_plain_without_color() {
    const std::string root = make_test_fixture("lap-plain", "");
    const auto r = run("cd " + root + " && " + g_vcpm + " test smoke");
    CHECK_MSG(r.code == 0, "vcpm test must succeed: " + r.out);
    CHECK_MSG(r.out.find("passed") != std::string::npos,
              "the victory lap is a FEATURE, not an easter-egg-only line: " +
                  r.out);
    CHECK_MSG(r.out.find("\x1b[") == std::string::npos,
              "no favorite, no tint, no bytes: " + r.out);
}

static void test_victory_lap_tints_on_a_real_tty() {
    const std::string root =
        make_test_fixture("lap-tty", "\"favoriteColor\": \"red\",");
    // The pty oracle: `script` allocates a real terminal. The victory line
    // must wear the favorite's SGR code — red is 31 in the basic palette.
    std::error_code ec;
    const std::string vcpm_abs = fs::canonical(g_vcpm, ec);
    CHECK_MSG(!ec, "the product path must canonicalize for the pty run");
#if defined(__APPLE__)
    // The BSD dialect: the command rides as positional words after the
    // typescript file; -q keeps the session quiet. GNU's -qec has no BSD
    // counterpart — the flag sets diverge, the pty oracle is the same.
    const auto r = run("script -q /dev/null sh -c \"cd '" + root +
                       "' && '" + vcpm_abs + "' test smoke\"");
#else
    const auto r = run("script -qec \"cd '" + root + "' && '" + vcpm_abs +
                       "' test smoke\" /dev/null");
#endif
    CHECK_MSG(r.code == 0, "the pty run must succeed: " + r.out);
    CHECK_MSG(r.out.find("\x1b[31m") != std::string::npos,
              "on a TTY the victory lap must wear the favorite color: " +
                  r.out);
}

// ---------------------------------------------------------------------------
// 3. `vcpm colors` — the hidden verb
// ---------------------------------------------------------------------------

static void test_colors_marks_the_favorite() {
    const std::string root =
        make_test_fixture("colors-fav", "\"favoriteColor\": \"red\",");
    const auto r = run("cd " + root + " && " + g_vcpm + " colors");
    CHECK_MSG(r.code == 0, "vcpm colors must succeed: " + r.out);
    CHECK_MSG(r.out.find("\x1b[") != std::string::npos,
              "the palette is printed in ANSI (this verb's WHOLE JOB is "
              "color): " + r.out);
    CHECK_MSG(line_with_both(r.out, "red", "this project's favorite"),
              "the favorite's own palette line must carry the spotlight: " +
                  r.out);
}

static void test_colors_case_insensitive_lookup() {
    const std::string root =
        make_test_fixture("colors-case", "\"favoriteColor\": \"RED\",");
    const auto r = run("cd " + root + " && " + g_vcpm + " colors");
    CHECK_MSG(r.code == 0, "vcpm colors must succeed: " + r.out);
    CHECK_MSG(line_with_both(r.out, "red", "this project's favorite"),
              "\"RED\" and \"red\" are one color (case-insensitive lookup): " +
                  r.out);
}

static void test_colors_unknown_favorite_shrugs() {
    const std::string root =
        make_test_fixture("colors-unknown", "\"favoriteColor\": \"mauve\",");
    const auto r = run("cd " + root + " && " + g_vcpm + " colors");
    CHECK_MSG(r.code == 0, "an unknown color must NOT kill the rainbow: " +
                               r.out);
    CHECK_MSG(r.out.find("mauve") != std::string::npos &&
                  r.out.find("not in the known palette") != std::string::npos,
              "the shrug must be honest — name the color, name the law: " +
                  r.out);
    CHECK_MSG(line_with_both(r.out, "red", "this project's favorite") ==
                  false,
              "an unresolvable favorite spotlights NOTHING: " + r.out);
}

static void test_colors_without_favorite_notes_honestly() {
    const std::string root = make_test_fixture("colors-nofav", "");
    const auto r = run("cd " + root + " && " + g_vcpm + " colors");
    CHECK_MSG(r.code == 0, "vcpm colors must succeed: " + r.out);
    CHECK_MSG(r.out.find("no favorite color") != std::string::npos,
              "the absence must be stated, not hidden: " + r.out);
    CHECK_MSG(r.out.find("red") != std::string::npos,
              "the palette still prints (the rainbow is complete without "
              "you): " + r.out);
}

static void test_colors_outside_any_project() {
    const std::string empty = g_tmp + "/nowhere";
    fs::create_directories(empty);
    const auto r = run("cd " + empty + " && " + g_vcpm + " colors");
    CHECK_MSG(r.code == 0,
              "the rainbow works even with no vcpm.json in sight: " + r.out);
    CHECK_MSG(r.out.find("no favorite color") != std::string::npos,
              "no manifest, no favorite — the honest note still rides: " +
                  r.out);
}

int main(int argc, char** argv) {
    if (argc > 1) {
        // The house idiom (every suite): the fixtures cd into their own
        // directories, so a relative "build/vcpm" would vanish — the product
        // path rides ABSOLUTE from here on.
        std::error_code ec;
        auto abs = fs::canonical(fs::path(argv[1]), ec);
        g_vcpm = ec ? argv[1] : abs.string();
    }
    g_tmp = make_tmpdir();

    test_favorite_color_parses();
    test_favorite_color_absent_is_fine();
    test_favorite_color_type_dies();
    test_favorite_color_empty_dies();
    test_favorite_color_bool_dies();
    test_victory_lap_exists_and_is_tty_gated();
    test_victory_lap_plain_without_color();
    test_victory_lap_tints_on_a_real_tty();
    test_colors_marks_the_favorite();
    test_colors_case_insensitive_lookup();
    test_colors_unknown_favorite_shrugs();
    test_colors_without_favorite_notes_honestly();
    test_colors_outside_any_project();

    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    return harness::summary("test_favorite_color");
}