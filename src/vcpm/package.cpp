// src/vcpm/package.cpp — the package organ: the release archive.
#include "vcpm/package.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "vcpm/cli_util.hpp"
#include "vcpm/manifest.hpp"
#include "vcpm/sha256.hpp"

namespace fs = std::filesystem;

namespace vcpm::cli {

namespace {

// THE USTAR WRITER — one regular-file member: a 512-byte header, the
// bytes, NUL padding to the block boundary. THE REPRODUCIBILITY LAW made
// explicit: the caller hands over sorted members; mtime 0 and ownership
// 0:0 are baked in here; the mode rides the file's own permission bits
// (same tree, same bytes — the law). Written in-process because the old
// invocation was a lie on hosts whose tar speaks another dialect: bsdtar
// has no --sort/--mtime/--owner, and the tar|zstd pipeline laundered
// tar's death behind zstd's zero (the exit-code-laundering class — dead
// by construction). Names that outgrow the 100-byte field split into
// ustar's prefix field at a '/' boundary — the format's own escape hatch,
// never a truncation lie.
bool write_ustar_member(std::ostream& out, const std::string& name,
                        const std::string& data, const fs::path& src) {
    std::string prefix, member = name;
    if (member.size() > 99) {
        for (size_t i = member.size(); i-- > 0;) {
            if (member[i] != '/') continue;
            if (i <= 155 && member.size() - i - 1 <= 99) {
                prefix = member.substr(0, i);
                member = member.substr(i + 1);
                break;
            }
        }
        if (member.size() > 99) return false; // unrepresentable — honest death
    }
    std::error_code ec;
    const auto perms = fs::status(src, ec).permissions();
    if (ec) return false;
    unsigned mode = 0;
    if ((perms & fs::perms::owner_read) != fs::perms::unknown) mode |= 0400;
    if ((perms & fs::perms::owner_write) != fs::perms::unknown) mode |= 0200;
    if ((perms & fs::perms::owner_exec) != fs::perms::unknown) mode |= 0100;
    if ((perms & fs::perms::group_read) != fs::perms::unknown) mode |= 0040;
    if ((perms & fs::perms::group_write) != fs::perms::unknown) mode |= 0020;
    if ((perms & fs::perms::group_exec) != fs::perms::unknown) mode |= 0010;
    if ((perms & fs::perms::others_read) != fs::perms::unknown) mode |= 0004;
    if ((perms & fs::perms::others_write) != fs::perms::unknown) mode |= 0002;
    if ((perms & fs::perms::others_exec) != fs::perms::unknown) mode |= 0001;

    unsigned char hdr[512] = {0};
    std::memcpy(hdr, member.data(), member.size());
    if (!prefix.empty())
        std::memcpy(hdr + 345, prefix.data(), prefix.size());
    std::snprintf(reinterpret_cast<char*>(hdr + 100), 8, "%07o", mode);
    std::snprintf(reinterpret_cast<char*>(hdr + 108), 8, "%07o", 0u); // uid
    std::snprintf(reinterpret_cast<char*>(hdr + 116), 8, "%07o", 0u); // gid
    std::snprintf(reinterpret_cast<char*>(hdr + 124), 12, "%011o",
                  static_cast<unsigned long long>(data.size()));
    std::snprintf(reinterpret_cast<char*>(hdr + 136), 12, "%011o", 0ull);
    hdr[156] = '0'; // typeflag: regular file
    std::memcpy(hdr + 257, "ustar", 5);
    hdr[263] = '0';
    hdr[264] = '0'; // version
    std::memcpy(hdr + 265, "root", 4); // uname, fixed with uid 0
    std::memcpy(hdr + 297, "root", 4); // gname
    // The checksum: the field counts as eight spaces while summing.
    std::memset(hdr + 148, ' ', 8);
    unsigned long sum = 0;
    for (int i = 0; i < 512; ++i) sum += hdr[i];
    std::snprintf(reinterpret_cast<char*>(hdr + 148), 8, "%06o", sum);
    hdr[154] = 0;
    hdr[155] = ' ';

    out.write(reinterpret_cast<const char*>(hdr), 512);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    const size_t pad = (512 - data.size() % 512) % 512;
    if (pad) {
        const char zeros[512] = {0};
        out.write(zeros, static_cast<std::streamsize>(pad));
    }
    return out.good();
}

} // namespace

// --- Package — the release archive ------------------------------------
//
// `vcpm package [--format tar.zst|zip] [--prefix <dir>] [vcpm.json]` bundles
// the STAGED install tree into a distributable archive. The receipt
// (<prefix>/share/<name>/.vcpm-receipt.json — the staging truth) is the
// manifest of record: every listed file is VERIFIED (existence + SHA-256 —
// a mismatch dies naming the file, expected AND actual) before anything is
// bundled. The receipt itself rides the archive (self-describing — the
// recipient verifies and uninstalls). THE REPRODUCIBILITY LAW (the spec's
// own word): the tar.zst channel is byte-identical across runs — sorted
// members, fixed mtime (@0), fixed ownership (0/0, numeric), deterministic
// compression. .deb awaits a deb box (the probe law — dpkg-deb decides;
// not built).

int cmd_package(int argc, char** argv) {
    std::string format = "tar.zst";
    std::string prefix;
    std::string manifest = "vcpm.json";
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--format" || a.rfind("--format=", 0) == 0) {
            if (a == "--format") {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--format' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                format = argv[++i];
            } else {
                format = a.substr(9);
            }
            continue;
        }
        if (a == "--prefix" || a.rfind("--prefix=", 0) == 0) {
            if (a == "--prefix") {
                if (i + 1 >= argc) {
                    std::fputs("vcpm: error: flag '--prefix' requires a"
                               " value\n",
                               stderr);
                    return 1;
                }
                prefix = argv[++i];
            } else {
                prefix = a.substr(9);
            }
            continue;
        }
        manifest = a; // the positional contract (the manifest path)
    }
    // THE CLOSED SET: an unknown format dies HERE, naming the members —
    // never a mystery archive at the end.
    if (format != "tar.zst" && format != "zip" && format != "appimage") {
        std::fprintf(stderr,
                     "vcpm: error: unknown package format \"%s\" (the closed"
                     " set: tar.zst, zip, appimage)\n",
                     format.c_str());
        return 1;
    }
    // The prefix law (the install law's own posture): the flag is intent,
    // the env is ambient, neither is a lie.
    if (prefix.empty()) {
        if (const char* env = std::getenv("VCPM_PREFIX"); env && *env)
            prefix = env;
    }
    if (prefix.empty()) {
        std::fputs("vcpm: error: no prefix given; pass --prefix <dir> or set"
                   " VCPM_PREFIX\n",
                   stderr);
        return 1;
    }

    // The manifest: the name + the version (the total parser's channel —
    // invalid JSON dies with its own file:line:col diagnostics).
    std::ifstream min(manifest, std::ios::binary);
    std::ostringstream mss;
    mss << min.rdbuf();
    const auto vr = vcpm::manifest::validate(mss.str(), manifest);
    if (!vr.ok) return print_diagnostics(manifest, vr.errors);
    const std::string& name = vr.manifest.name;

    // THE RECEIPT — the staging truth. Absent: honest death naming the
    // path (the install-first pointer, not a mystery).
    const fs::path receipt_path =
        fs::path(prefix) / "share" / name / ".vcpm-receipt.json";
    std::error_code ec;
    if (!fs::is_regular_file(receipt_path, ec)) {
        std::fprintf(stderr,
                     "vcpm: error: no install receipt at %s; run `vcpm"
                     " install --prefix <dir>` first\n",
                     receipt_path.string().c_str());
        return 1;
    }
    std::ifstream rin(receipt_path, std::ios::binary);
    std::ostringstream rss;
    rss << rin.rdbuf();
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(rss.str());
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s is not valid JSON: %s\n",
                     receipt_path.string().c_str(), e.what());
        return 1;
    }
    if (!doc.contains("files") || !doc["files"].is_object()) {
        std::fprintf(stderr,
                     "vcpm: error: receipt %s has no \"files\" object\n",
                     receipt_path.string().c_str());
        return 1;
    }

    // VERIFY EVERY LISTED FILE (existence + SHA-256) — the receipt is the
    // manifest of record; a tampered tree dies naming the file, expected
    // AND actual (the debug gold). std::map: iteration order is the sorted
    // law, made explicit (nlohmann objects are ordered maps too — the
    // receipt was dumped sorted).
    std::map<std::string, std::string> listed;
    for (auto it = doc["files"].begin(); it != doc["files"].end(); ++it) {
        if (!it.value().is_string()) {
            std::fprintf(stderr,
                         "vcpm: error: receipt entry \"%s\" has a non-string"
                         " hash\n",
                         it.key().c_str());
            return 1;
        }
        listed[it.key()] = it.value().get<std::string>();
    }
    std::vector<std::string> files;
    for (const auto& kv : listed) {
        const fs::path f = fs::path(prefix) / kv.first;
        if (!fs::is_regular_file(f, ec)) {
            std::fprintf(stderr,
                         "vcpm: error: receipt lists \"%s\" but it is"
                         " missing under %s\n",
                         kv.first.c_str(), prefix.c_str());
            return 1;
        }
        std::ifstream fin(f, std::ios::binary);
        std::ostringstream bytes;
        bytes << fin.rdbuf();
        const std::string actual = vcpm::sha256::hex(bytes.str());
        if (actual != kv.second) {
            std::fprintf(stderr,
                         "vcpm: error: receipt hash mismatch for \"%s\""
                         " (expected %s, got %s)\n",
                         kv.first.c_str(), kv.second.c_str(),
                         actual.c_str());
            return 1;
        }
        files.push_back(kv.first);
    }
    // The receipt itself rides the archive (self-describing: the recipient
    // verifies, uninstalls, and knows what it holds).
    files.push_back(
        "share/" + name + "/.vcpm-receipt.json");
    std::sort(files.begin(), files.end());

    // THE APPIMAGE SHAPE (V2.4): stage an AppDir — usr/bin/<app>, usr/lib/
    // (the project's shared libs, bundled self-contained), <name>.desktop,
    // AppRun, .DirIcon (when the project ships one) — then finalize with
    // appimagetool WHEN PRESENT; degrade to a plain AppDir with instructions
    // when absent (the probe law — appimagetool decides). THE SELF-CONTAINED
    // LAW: the AppDir's app runs from any cwd, without the source tree.
    if (format == "appimage") {
        const std::string appdir_name = name + ".AppDir";
        const fs::path appdir = appdir_name;
        std::error_code aec;
        fs::remove_all(appdir, aec); // the fresh-root law (a stale AppDir is
                                     // an idempotence lie)
        fs::create_directories(appdir / "usr" / "bin", aec);
        fs::create_directories(appdir / "usr" / "lib", aec);
        if (aec) {
            std::fprintf(stderr,
                         "vcpm: error: cannot stage the AppDir: %s\n",
                         aec.message().c_str());
            return 1;
        }

        std::string app_bin; // the first app binary's basename (Exec/AppRun)
        for (const auto& rel : files) {
            const fs::path src = fs::path(prefix) / rel;
            if (rel.rfind("bin/", 0) == 0) {
                // The app binary -> usr/bin/<basename>, executable.
                const std::string base = fs::path(rel).filename().string();
                std::error_code cec;
                fs::copy_file(src, appdir / "usr" / "bin" / base,
                              fs::copy_options::overwrite_existing, cec);
                if (cec) {
                    std::fprintf(stderr,
                                 "vcpm: error: cannot stage %s: %s\n",
                                 rel.c_str(), cec.message().c_str());
                    return 1;
                }
                fs::permissions(appdir / "usr" / "bin" / base,
                                fs::perms::owner_exec | fs::perms::group_exec |
                                    fs::perms::others_exec,
                                fs::perm_options::add, cec);
                if (app_bin.empty()) app_bin = base;
            } else if (rel.rfind("lib/", 0) == 0 &&
                       rel.find(".so") != std::string::npos) {
                // The project's shared lib -> usr/lib/<basename>. copy_file
                // FOLLOWS the staged symlink chain, so usr/lib carries the
                // REAL bytes under the soname the app NEEDs.
                const std::string base = fs::path(rel).filename().string();
                std::error_code cec;
                fs::copy_file(src, appdir / "usr" / "lib" / base,
                              fs::copy_options::overwrite_existing, cec);
                if (cec) {
                    std::fprintf(stderr,
                                 "vcpm: error: cannot bundle %s: %s\n",
                                 rel.c_str(), cec.message().c_str());
                    return 1;
                }
            } else if (rel.rfind("share/", 0) == 0 &&
                       rel.size() > 4 &&
                       (rel.compare(rel.size() - 4, 4, ".png") == 0 ||
                        rel.compare(rel.size() - 4, 4, ".svg") == 0) &&
                       !fs::exists(appdir / ".DirIcon", aec)) {
                // The shipped icon becomes .DirIcon (the first one wins —
                // the receipt is sorted, so the choice is deterministic).
                fs::copy_file(src, appdir / ".DirIcon",
                              fs::copy_options::overwrite_existing, aec);
            }
        }

        if (app_bin.empty()) {
            std::fprintf(stderr,
                         "vcpm: error: the install tree stages no app binary"
                         " — nothing to run in the AppDir\n");
            return 1;
        }

        // The desktop entry (the freedesktop spec's required members).
        {
            std::ofstream d(appdir / (name + ".desktop"), std::ios::binary);
            d << "[Desktop Entry]\n"
              << "Type=Application\n"
              << "Name=" << name << "\n"
              << "Exec=" << app_bin << "\n"
              << "Icon=" << name << "\n";
        }

        // AppRun: the launcher — LD_LIBRARY_PATH -> usr/lib (the bundled
        // libs), then exec the app. readlink -f finds the AppDir from any
        // cwd (the self-contained law).
        {
            std::ofstream r(appdir / "AppRun", std::ios::binary);
            r << "#!/bin/sh\n"
              << "HERE=\"$(dirname \"$(readlink -f \"$0\")\")\"\n"
              << "export LD_LIBRARY_PATH=\"$HERE/usr/lib:$LD_LIBRARY_PATH\"\n"
              << "exec \"$HERE/usr/bin/" << app_bin << "\" \"$@\"\n";
            fs::permissions(appdir / "AppRun",
                            fs::perms::owner_exec | fs::perms::group_exec |
                                fs::perms::others_exec,
                            fs::perm_options::add, aec);
        }

        // Finalize: appimagetool WHEN PRESENT; degrade to a plain AppDir
        // with instructions when absent (the probe law).
        const std::string image =
            name + (vr.manifest.version.empty() ? std::string()
                                                : "-" + vr.manifest.version) +
            ".AppImage";
        if (have_command("appimagetool")) {
            std::string out;
            const int rc = capture_cmd("appimagetool '" + appdir.string() +
                                           "' '" + image + "'",
                                       out);
            if (rc == 0) {
                std::printf("vcpm: packaged the AppImage %s\n",
                            image.c_str());
                return 0;
            }
            std::fprintf(stderr,
                         "vcpm: warning: appimagetool failed (rc=%d); the"
                         " plain AppDir is at %s\n%s\n",
                         rc, appdir.string().c_str(), out.c_str());
            return 1;
        }
        std::printf("vcpm: appimagetool not found — the plain AppDir is at"
                    " %s\n",
                    appdir.string().c_str());
        std::printf("vcpm:   run it:  ./%s/AppRun\n", appdir_name.c_str());
        std::printf("vcpm:   package: install appimagetool to produce %s\n",
                    image.c_str());
        return 0;
    }

    // The archive name: <name>[-<version>].<ext> (the version when declared
    // — the manifest's own words).
    const std::string ext = (format == "zip") ? "zip" : "tar.zst";
    const std::string archive =
        name + (vr.manifest.version.empty() ? std::string()
                                            : "-" + vr.manifest.version) +
        "." + ext;

    // THE TWO SHAPES. tar.zst: the reproducibility law — sorted members,
    // fixed mtime (0), fixed ownership (0:0) — written IN-PROCESS (the
    // ustar writer IS the law, on every host's tar or none), then zstd as
    // its own CHECKED command: no pipeline, no laundered deaths (a failed
    // zstd dies by name; the old tar|zstd pipe hid tar's failure behind
    // zstd's zero and announced a 13-byte "archive" as a success).
    // zip: -X (no extra fields), sorted member list.
    if (format == "tar.zst") {
        const std::string tmp = archive + ".tar.tmp";
        std::ofstream tar_out(tmp, std::ios::binary | std::ios::trunc);
        if (!tar_out) {
            std::fprintf(stderr, "vcpm: error: cannot write %s\n",
                         tmp.c_str());
            return 1;
        }
        bool ok = true;
        for (const auto& rel : files) {
            const fs::path src = fs::path(prefix) / rel;
            std::ifstream fin(src, std::ios::binary);
            if (!fin) {
                std::fprintf(stderr,
                             "vcpm: error: cannot read %s for"
                             " packaging\n",
                             src.string().c_str());
                ok = false;
                break;
            }
            std::ostringstream data;
            data << fin.rdbuf();
            if (!write_ustar_member(tar_out, rel, data.str(), src)) {
                std::fprintf(stderr,
                             "vcpm: error: cannot write ustar member"
                             " \"%s\"\n",
                             rel.c_str());
                ok = false;
                break;
            }
        }
        if (ok) {
            // The terminator: two zero blocks (the format's own
            // end-of-archive word).
            const char zeros[1024] = {0};
            tar_out.write(zeros, sizeof zeros);
            ok = tar_out.good();
        }
        tar_out.close();
        if (!ok) {
            std::remove(tmp.c_str());
            return 1;
        }
        // zstd -f: re-packaging OVERWRITES (a release archive is a build
        // artifact — idempotent by law; zstd's default refuses, and the
        // refusal once made a reproducibility check pass by accident).
        std::string zout;
        if (capture_cmd("zstd -q -f -o '" + archive + "' '" + tmp + "'",
                        zout) != 0) {
            std::fprintf(stderr, "vcpm: error: zstd failed:\n%s\n",
                         zout.c_str());
            std::remove(tmp.c_str());
            return 1;
        }
        std::remove(tmp.c_str());
    } else {
        // zip against an existing archive UPDATES it (stale entries persist
        // — an idempotence lie): the fresh-archive law, rm -f first (a
        // release archive is a build artifact, like every ninja output).
        std::string cmd = "rm -f '" + fs::absolute(archive, ec).string() +
                          "' && cd '" + prefix + "' && zip -q -X '" +
                          fs::absolute(archive, ec).string() + "'";
        for (const auto& f : files) cmd += " '" + f + "'";
        std::string out;
        if (capture_cmd(cmd, out) != 0) {
            std::fprintf(stderr, "vcpm: error: packaging failed:\n%s\n",
                         out.c_str());
            return 1;
        }
    }
    std::printf("vcpm: packaged %zu files to %s\n", files.size(),
                archive.c_str());
    return 0;
}

}  // namespace vcpm::cli
