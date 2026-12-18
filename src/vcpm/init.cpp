// src/vcpm/init.cpp — the init organ: the zero-friction scaffold.
#include "vcpm/init.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "vcpm/config.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

// --- Init — the zero-friction scaffold -------------------------------
//
// `vcpm init [--app|--lib]` scaffolds an idiomatic, immediately buildable
// project in the CURRENT directory: vcpm.json + src/main.cpp +
// tests/test_smoke.cpp + .clangd (CompilationDatabase: .build — the LSP
// contract; compdb rides generate_project, so the first `vcpm build` births
// it). The proof of the scaffold is the LIFECYCLE: build, run, test — all
// wired through the manifest's own scripts. THE REFUSAL LAW: the manifest is
// the project's identity — any scaffold target already present dies naming
// it, never an overwrite. --app and --lib are mutually exclusive (one shape
// per project); the default is --app.

int cmd_init(int argc, char** argv) {
    bool want_app = false, want_lib = false;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--app") {
            want_app = true;
            continue;
        }
        if (a == "--lib") {
            want_lib = true;
            continue;
        }
        std::fprintf(stderr, "vcpm init: unexpected argument \"%s\"\n",
                     a.c_str());
        return 1;
    }
    if (want_app && want_lib) {
        std::fputs("vcpm init: --app and --lib are mutually exclusive\n",
                   stderr);
        return 1;
    }
    const bool lib = want_lib;

    // THE REFUSAL LAW: never an overwrite. The manifest is the identity; the
    // sources are the content — any one of them present means a project (or
    // a collision) already lives here.
    for (const char* f :
         {"vcpm.json", "src/main.cpp", "tests/test_smoke.cpp"}) {
        std::error_code ec;
        if (fs::exists(f, ec)) {
            std::fprintf(stderr,
                         "vcpm init: refusing to overwrite %s — this "
                         "directory already looks like a project\n",
                         f);
            return 1;
        }
    }

    // The project name: the directory's OWN name (the platform's words —
    // nothing invented). JSON-string-escaped (a pathologic dir name dies in
    // the parser, not in the scaffold).
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    std::string name = ec ? std::string("vcpm-project")
                          : cwd.filename().string();
    std::string escaped;
    for (const char c : name) {
        if (c == '"' || c == '\\') escaped += '\\';
        escaped += c;
    }
    name = escaped;

    // THE SCAFFOLD. App: an app + tests target, start + test scripts. Lib:
    // a lib + a tests target that LINKS it (the in-project lib channel —
    // the array form of "deps"), a test script. Both: the smoke test
    // proves the lifecycle (app: trivially true; lib: it calls the lib).
    // The test script names .build/bin/test_smoke per the law: a test
    // target with glob src expands PER FILE — every source becomes its own
    // standalone binary named after its stem (the re-glob IS the feature).
    const std::string manifest =
        lib
            ? R"JSON({
  "name": ")JSON" + name + R"JSON(",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "lib": { "type": "lib", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"], "deps": ["lib"] }
  },
  "scripts": {
    "test": ".build/bin/test_smoke"
  }
})JSON"
            : R"JSON({
  "name": ")JSON" + name + R"JSON(",
  "std": "c++20",
  "warnings": true,
  "targets": {
    "app": { "type": "app", "src": ["src/*.cpp"] },
    "tests": { "type": "test", "src": ["tests/*.cpp"] }
  },
  "scripts": {
    "start": ".build/bin/app",
    "test": ".build/bin/test_smoke"
  }
})JSON";
    const std::string main_cpp =
        lib
            ? std::string(
                  "// The scaffold's library: one function, no main — the\n"
                  "// smoke test calls it (the lib channel, proven).\n"
                  "int scaffold_answer() { return 42; }\n")
            : std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int main() {\n"
                  "    std::printf(\"hello from vcpm\\n\");\n"
                  "    return 0;\n"
                  "}\n");
    const std::string smoke_cpp =
        lib
            ? std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int scaffold_answer(); // declared here; defined in "
                  "src/main.cpp\n"
                  "\n"
                  "int main() {\n"
                  "    if (scaffold_answer() != 42) {\n"
                  "        std::printf(\"smoke failed: scaffold_answer() "
                  "!= 42\\n\");\n"
                  "        return 1;\n"
                  "    }\n"
                  "    std::printf(\"smoke ok\\n\");\n"
                  "    return 0;\n"
                  "}\n")
            : std::string(
                  "#include <cstdio>\n"
                  "\n"
                  "int main() {\n"
                  "    std::printf(\"smoke ok\\n\");\n"
                  "    return 0;\n"
                  "}\n");
    const std::string clangd = "CompilationDatabase: .build\n";

    struct scaffold_file {
        const char* path;
        const std::string& content;
    };
    const scaffold_file files[] = {
        {"vcpm.json", manifest},
        {"src/main.cpp", main_cpp},
        {"tests/test_smoke.cpp", smoke_cpp},
        {".clangd", clangd},
    };
    for (const auto& f : files) {
        std::error_code fec;
        fs::create_directories(fs::path(f.path).parent_path(), fec);
        std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
        out << f.content;
        out.close();
        if (!out) {
            std::fprintf(stderr, "vcpm init: cannot write %s\n", f.path);
            return 1;
        }
    }
    // .gitignore hygiene — .build/ and .dependencies/ are generated:
    // append-once (the same law the config block rides for .vcpmrc); a
    // pre-existing .gitignore keeps every byte.
    vcpm::config::ensure_gitignored(".gitignore", ".build/");
    vcpm::config::ensure_gitignored(".gitignore", ".dependencies/");
    std::printf("vcpm: scaffolded %s project \"%s\" in %s\n",
                lib ? "lib" : "app", name.c_str(), cwd.string().c_str());
    return 0;
}

}  // namespace vcpm::cli
