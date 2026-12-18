// src/vcpm/export.cpp — the export organ: the IDE doorway.
#include "vcpm/export.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "vcpm/build.hpp"
#include "vcpm/cli_util.hpp"
#include "vcpm/export_ir.hpp"
#include "vcpm/resolution.hpp"
#include "vcpm/template.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

// --- Export — the IDE doorway ---------------------------------------
//
// `vcpm export <ide> --out <dir>` lowers the RESOLVED graph into the
// canonical deterministic JSON IR at <dir>/export-ir.json AND renders the
// multi-file IDE bundle from it (the template engine). The closed IDE
// set: vs2022 | xcode. THE LAW: no template lives in this
// repo — bundles resolve at RUNTIME: --template-dir <path> (the bundle
// dir itself) > $VCPM_TEMPLATE_PATH/<ide> >
// ~/.local/share/vcpm/templates/<ide>; absent: the honest death naming
// every location searched (never a silent IR-only export). --out is
// REQUIRED — the bundle needs a home, and a silent default is a lie. The
// target axis is a known citizen here (the spec's own CLI example carries
// --target).

int cmd_export(int argc, char** argv) {
    // The axis is stripped first — --target is a known citizen
    // here, not an "unknown flag".
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (!resolve_target_axis(args)) return 1;

    std::string ide, out, template_dir;
    std::vector<std::string> positional;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--out") {
            if (i + 1 >= args.size()) {
                std::fputs("vcpm export: --out needs a directory\n", stderr);
                return 1;
            }
            out = args[++i];
        } else if (a == "--template-dir") {
            if (i + 1 >= args.size()) {
                std::fputs("vcpm export: --template-dir needs a path\n",
                           stderr);
                return 1;
            }
            template_dir = args[++i];
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "vcpm: error: unknown flag '%s'\n",
                         a.c_str());
            return 1;
        } else {
            positional.push_back(a);
        }
    }
    if (positional.empty()) {
        std::fputs("vcpm export: missing <ide> (built-in: vs2022, xcode)\n",
                   stderr);
        return 1;
    }
    ide = positional[0];
    if (ide != "vs2022" && ide != "xcode") {
        std::fprintf(stderr,
                     "vcpm: error: unknown IDE '%s' — built-in exporters: "
                     "vs2022, xcode\n",
                     ide.c_str());
        return 1;
    }
    if (out.empty()) {
        std::fputs("vcpm export: --out <dir> is required\n", stderr);
        return 1;
    }
    const std::string manifest =
        positional.size() > 1 ? positional[1] : "vcpm.json";

    // THE BUNDLE LAW, fail fast: resolve + load the bundle BEFORE any
    // product is written — a missing or malformed bundle dies with zero
    // side effects (no half-rendered bundles, no stray .build).
    const auto found =
        vcpm::template_engine::find_bundle(ide, template_dir);
    if (!found.ok) {
        std::fprintf(stderr, "vcpm: error: %s\n", found.searched.c_str());
        return 1;
    }
    const auto bl = vcpm::template_engine::load_bundle(found.dir);
    if (!bl.ok) {
        std::fprintf(stderr, "vcpm: error: bundle '%s': %s\n",
                     found.dir.string().c_str(), bl.error.c_str());
        return 1;
    }

    // The FULL resolution pipeline — the same one `build` rides (merges,
    // when-fold, probes): the IR is lowered from the
    // RESOLVED model, never from the raw file (the spec's own word).
    const auto g = generate_project(manifest);
    if (!g.ok) return 1;

    const platform_id plat = current_platform_identity();
    const vcpm::export_ir::platform_view pv{plat.os, plat.arch, plat.triple};
    const auto ir =
        vcpm::export_ir::lower(g.manifest, fs::path(g.root_s), pv);

    const fs::path out_dir = fs::path(out);
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (ec) {
        std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                     out.c_str(), ec.message().c_str());
        return 1;
    }
    const fs::path ir_path = out_dir / "export-ir.json";
    std::ofstream file(ir_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                     ir_path.string().c_str());
        return 1;
    }
    // THE DETERMINISM LAW, serialized: nlohmann's objects are ordered maps
    // (sorted keys) and every array is inserted in sorted order — two runs
    // are BYTE-IDENTICAL (the law, pinned by test_export).
    file << ir.dump(2) << "\n";
    file.close();
    if (!file) {
        std::fprintf(stderr, "vcpm: error: write failed for %s\n",
                     ir_path.string().c_str());
        return 1;
    }

    // THE BUNDLE RENDERING — every bundle file, in bundle.json order:
    // project-level files render against the IR ROOT; "each" files render
    // ONCE PER ITEM of the named IR array (the item is the context). The
    // output path pattern renders through the SAME engine ({{name}}.vcxproj
    // → myapp.vcxproj); intermediate directories are born on demand.
    size_t rendered = 0;
    for (const auto& bf : bl.b.files) {
        std::ifstream tf(found.dir / bf.tmpl, std::ios::binary);
        if (!tf) {
            std::fprintf(stderr, "vcpm: error: cannot read template '%s'\n",
                         (found.dir / bf.tmpl).string().c_str());
            return 1;
        }
        std::ostringstream ts;
        ts << tf.rdbuf();
        const std::string tmpl_text = ts.str();

        auto render_pair = [&](const nlohmann::json& ctx,
                               const std::string& what) -> bool {
            const auto op = vcpm::template_engine::render(ctx, bf.out);
            if (!op.ok) {
                std::fprintf(stderr,
                             "vcpm: error: output path of '%s': %s\n",
                             what.c_str(), op.error.c_str());
                return false;
            }
            const auto tr = vcpm::template_engine::render(ctx, tmpl_text);
            if (!tr.ok) {
                std::fprintf(stderr, "vcpm: error: template '%s': %s\n",
                             bf.tmpl.c_str(), tr.error.c_str());
                return false;
            }
            const fs::path dst = out_dir / op.text;
            std::error_code dec;
            fs::create_directories(dst.parent_path(), dec);
            if (dec) {
                std::fprintf(stderr, "vcpm: error: cannot create %s: %s\n",
                             dst.parent_path().string().c_str(),
                             dec.message().c_str());
                return false;
            }
            std::ofstream of(dst, std::ios::binary | std::ios::trunc);
            if (!of) {
                std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                             dst.string().c_str());
                return false;
            }
            of << tr.text;
            of.close();
            if (!of) {
                std::fprintf(stderr, "vcpm: error: write failed for %s\n",
                             dst.string().c_str());
                return false;
            }
            ++rendered;
            return true;
        };

        if (bf.each.empty()) {
            if (!render_pair(ir, bf.out)) return 1;
        } else {
            const nlohmann::json* arr =
                vcpm::template_engine::resolve(ir, bf.each);
            if (arr == nullptr || !arr->is_array()) {
                std::fprintf(stderr,
                             "vcpm: error: template '%s': \"each\" path"
                             " '%s' is not an array in the IR\n",
                             bf.tmpl.c_str(), bf.each.c_str());
                return 1;
            }
            for (const auto& item : *arr)
                if (!render_pair(item, bf.out)) return 1;
        }
    }
    std::printf("vcpm: wrote %s + %zu bundle file(s) (%s)\n",
                ir_path.string().c_str(), rendered, ide.c_str());
    return 0;
}

}  // namespace vcpm::cli
