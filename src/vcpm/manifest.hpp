// src/vcpm/manifest.hpp — the vcpm.json schema: closed, precise, recovering.
//
// The schema's entire special-case budget is FOUR target types: app|lib|test|
// custom. Unknown fields die HERE, at parse time, with file:line:col: error:
// diagnostics — not at build time with a ninja mystery. Validation RECOVERS:
// independent violations all get reported, not bail-at-first.
//
// The VALUE DOMAINS are pinned where they become flags: std ∈
// {c++17,c++20,c++23}, optimize ∈ [0,3], linkage ∈ {static,shared}, plus the
// in-project channels src (globs) and deps (must name lib targets). The
// emitter (src/vcpm/ninja.hpp) turns meaning into probed toolchain flags —
// raw flags never leak into the manifest.
//
// The custom channels are cmd, inputs, outputs (type-appropriateness enforced
// at parse time) and after (universal ordering: names declared targets, wired
// order-only by the emitter). Shaders, avif transforms, and codegen all ride
// these four; the schema holds ZERO product knowledge.
#pragma once

#include "vcpm/hostdeps.hpp"
#include "vcpm/json.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vcpm::manifest {

// One platform block of a target — DATA, never control flow. A block
// carries optional predicates (os/arch/triple: arrays of strings; a block
// matches when EVERY predicate list present contains the target platform's
// value — AND across predicate kinds, OR within a list; a block with NO
// predicates matches unconditionally) and optional merge fields (src,
// defines, systemLibs, frameworks, asmFlags, exports, deps) that fold into
// the target when it matches.
// The closed shape is enforced at parse time; the merge itself is a model-
// level pass in resolution.cpp (merge_when_blocks), evaluated against the
// probed target platform. The deps channel is FIRST-WINS; the systemLibs
// channel is the target's OWN link layer (append, the defines precedent).
struct when_block {
    std::vector<std::string> os;
    std::vector<std::string> arch;
    std::vector<std::string> triple;
    std::vector<std::string> src;
    std::vector<std::string> defines;
    std::vector<std::string> system_libs;
    // The frameworks merge channel — a matching block's frameworks fold
    // into the TARGET's own link layer (append, the systemLibs precedent):
    // Apple-platform framework names, emitted as -framework on link edges.
    // An msvc target carrying them dies at emit (no msvc equivalent).
    std::vector<std::string> frameworks;
    // The asm merge channel — a matching block's asmFlags fold into
    // the TARGET's own flags (append, declaration order within the channel:
    // the defines precedent).
    std::vector<std::string> asm_flags;
    // The exports merge channel — a matching block's exports fold
    // into the target's allowlist (append, the defines precedent; the
    // emitter sorts + dedups, so declaration order is the wire's truth).
    std::vector<std::string> exports;
    std::vector<std::pair<std::string, std::string>> deps; // name -> spec
};

// One configure probe check. Wire shape (CAMELCASE LAW):
// { "define": NAME, one-of hasHeader|hasSymbol|compiles, optional headers[] }.
// The kinds are mutually exclusive at parse time (two die naming both; zero
// die naming the rule — there is no default channel: a check with no kind
// measures nothing, and silence about a measurement is a lie). "headers"
// (optional preincludes) rides ANY check: the measurement TU gets them
// before the probe body.
struct probe_check {
    std::string define;             // the macro name the verdict lands under
    std::string has_header;         // kind: header path (angle-include form)
    std::string has_symbol;         // kind: symbol name (probed extern "C")
    std::string compiles;           // kind: raw snippet, compiled as C++
    std::vector<std::string> headers; // optional preincludes, declaration order
};

// The top-level "probes" block — the declarative configure measurement.
// Closed shape {header, checks}: `header` names the generated header
// (<build_dir>/generated/<header>); `checks` is the declaration-ordered
// verdict list. ABSENT means no probes — the block never appears uninvited.
struct probe_block {
    std::string header;
    std::vector<probe_check> checks;
};

// A path dep's LOWERED probe — the dep's package name + its probe block. The
// merger records the demand (resolution never writes — the generation law);
// build.cpp measures it at generate time, writes <build>/generated/<pkg>/
// <header>, and wires that dir into every built-in target (the root-probe
// WIRE precedent, per package). A dep whose headers #include its generated
// config (the laf base/config.h shape) rides this channel: without it every
// lowered edge dies "No such file".
struct dep_probe {
    std::string pkg; // the dep package's name, sanitized to a safe dir name
    probe_block block;
};

struct target {
    std::string name;
    std::string type;                        // app | lib | test | custom | <plugin name>
    std::vector<std::string> src;              // source globs, project-root relative
    std::vector<std::string> deps;             // in-project lib targets consumed
    std::vector<std::string> defines;          // Per-target -D defines (the
                                                // when-merge channel; top-level
                                                // model.defines stays global)
    std::vector<std::string> system_libs;      // Per-target system libs
                                                // (the when-merge channel; bare
                                                // names → -l on link edges; a
                                                // static archive has no link step)
    std::vector<std::string> frameworks;       // Per-target Apple frameworks
                                                // (the when-merge channel; bare
                                                // names → -framework on link
                                                // edges; a static archive has no
                                                // link step — structural
                                                // exclusion, the systemLibs
                                                // precedent)
    // THE PER-TARGET SDK LANE — SDK selectivity wants PER-TARGET resolution,
    // NOT the global ext_deps bake. sdk_dep_names: the sdk-kind dep names
    // THIS target declares (object-form deps at parse; matching when-blocks
    // at fold) — the association fact that must survive the global m.deps
    // fold. The resolved vendor flags ride only this target's compile/link
    // edges.
    std::vector<std::string> sdk_dep_names;
    std::string sdk_cppflags;
    std::string sdk_libs;
    std::vector<when_block> when;              // Platform blocks
    std::vector<std::string> include_dirs;     // private to this target
    std::vector<std::string> public_include_dirs; // this target + consumers (CMake PUBLIC semantics)
    std::string linkage;                       // lib only: "static" (default) | "shared"
    // THE SOURCE LANGUAGE OVERRIDE — the CMake `set_source_files_properties
    // (... LANGUAGE CXX)` equivalent. Empty (default) = extension-based
    // routing (.c -> the C channel, everything else -> C++). "cxx" forces the
    // target's .c sources through the C++ channel (tc.cxx), so they compile
    // with C++ linkage (mangled symbols, exception unwinding) — aseprite
    // compiles its vendored lua this way. "c" is the explicit default. The
    // domain is closed but extensible (a future "c++20"-style value widens it).
    std::string lang;
    // The PCH channel — a project-root-relative header this target's
    // TUs get injected via -include (the emitter stages a copy + compiles
    // the .gch beside it: the probed deterministic discovery flow). Empty =
    // no PCH (the per-target switch).
    std::string pch;
    // UNITY BATCHING — the batch size (0 = off). The target's
    // sources group into consecutive chunks of this size; each batch becomes
    // ONE generated .cpp of #include lines, compiled as ONE translation
    // unit. Parse demands >= 1 (a batch of nothing is a lie).
    int unity = 0;
    // THE MODULES CHANNEL — the target's module INTERFACES (globs or
    // literal paths, project-root relative; the same expansion channel as
    // src). Each interface compiles to an object + a BMI side effect; the
    // importer edges ride an order-only dep on the interface object. The
    // emitter translates per the probed family (gcc's gcm.cache is implicit;
    // clang needs -fmodule-file). Empty = no interfaces.
    std::vector<std::string> modules;
    // THE ASM FLAGS — appended to the target's assembly compile
    // edges (.s rule as, .S rule as_cpp; the .asm channel joins when it
    // lands). Empty = no asm flags. Built-in types only (the compile-channel
    // exclusion: custom targets die at parse naming the member).
    std::vector<std::string> asm_flags;
    // THE NASM FORMAT OVERRIDE — the .asm channel's object format
    // (nasm's -f vocabulary: elf64, win64, macho64, ...). Empty = infer
    // from the ACTIVE triple (the emitter's fallback). Built-in types only.
    std::string nasm_format;
    // THE PER-TARGET OPTIMIZE — the target's OWN optimization level
    // (domain 0..3; -1 = absent, inherit the global channel). The dogfood's
    // per-.vcxproj <OptimizationLevel> is a PER-PROJECT fact; one global knob
    // cannot mirror it. Built-in types only (a custom target has no compile
    // edges — the exclusion rides at parse).
    int optimize = -1;
    // THE TARGET SYMBOL EXPORT ALLOWLIST — the public ABI of a
    // shared lib, declared as linker identifiers. The emitter translates
    // the MEANING into the platform's export map (GNU version script /
    // Apple exported-symbols list / MSVC module definition); raw flags
    // never ride the manifest (semantics in, flags out). Accepted on any
    // built-in lib (a static archive's public ABI belongs to the target
    // definition regardless of build flavor — the systemLibs precedent);
    // structurally inert unless linkage is shared (no solink edge exists).
    // app/test/custom die at parse: no dynamic symbol table to steer.
    std::vector<std::string> exports;
    // THE SHARED-VERSION CHANNEL — the versioned shared lib's version and
    // ABI soname, declared as MEANING (semantics in, flags out). Empty
    // shared_version = the historic unversioned .so law (no soname flag,
    // no symlinks — backcompat pinned in tests/test_soname.cpp).
    // shared_version "X.Y.Z" (the domain: three dot-separated non-negative
    // integers, pinned at parse) emits the REAL lib<name>.so.X.Y.Z, sets
    // the SONAME lib<name>.so.N via -Wl,-soname (N = the soname override,
    // else the major), and lays the lib<name>.so.N + lib<name>.so symlinks
    // — the distro law: no distro accepts an unversioned .so. soname: the
    // ABI number (digits only); requires shared_version (an orphan soname
    // names nothing — it dies at parse). Structurally inert unless linkage
    // is shared (the exports precedent); app/test/custom die at parse (the
    // exports jurisdiction).
    std::string shared_version;
    std::string soname;
    // Custom channels (custom-only; enforced at parse time):
    std::string cmd;                           // command template: {{in}}/{{out}}/{{stem}}
    std::vector<std::string> inputs;             // globs or literal paths, project-root relative
    std::vector<std::string> outputs;            // concrete paths or {{stem}} templates
    std::vector<std::string> after;              // any target type: ordering, not linking
    // The RAW target object, verbatim — set only for plugin-type targets
    // (type not in app|lib|test|custom). A plugin target's fields are the
    // plugin's business: vcpm forwards this through the stdio protocol as
    // "config" and imposes nothing. Null for built-in types.
    nlohmann::json config;
};

// A declared plugin. A bare entry ("glsl") binds the type "glsl" to the
// PATH executable vcpm-plugin-glsl; a path entry ("./tools/vcpm-plugin-atlas")
// binds the type derived from the basename minus the "vcpm-plugin-" prefix
// ("atlas"). Names are the binding: a target's type must EQUAL a declared
// plugin's name, checked at parse time.
struct plugin_decl {
    std::string entry;       // as written in the manifest
    std::string name;        // the derived binding name (= the target type)
    bool path_form = false;  // path entries carry '/' or start with '.'
};

// One asset staging rule of the install block: glob `from` (project-root
// relative) → `<to>` directory (prefix-relative), preserving the relative
// subdirectories below the glob's static prefix. Closed shape: {from, to},
// both required — a missing half dies at parse time, not at staging time.
struct install_asset {
    std::string from;
    std::string to;
};

// The value shape of a top-level dep. A dep value is EITHER a string
// version spec (resolved through pkg-config — the law) OR an object:
// { "libs": [bare names] } — the no-pkg-config channel for deps that ship no
// .pc file anywhere (facebook/yoga is the evidence: upstream ships none, and
// the vcpkg port installs CMake config only) — and/or { "features": [names] },
// vcpkg's OWN manifest object form mirrored verbatim (libavif is the evidence:
// it gates aom/dav1d/svt behind optional features; a bare "*" installs zero
// AV1 decoders). The resolver synthesizes -I<include>/-L<lib>/-l<name> from
// the vcpkg layout PROTOCOL (documented triplet layout, not filename
// archaeology) for the libs form; pkg-config is never consulted for it.
// features ride the INSTALL channel only — they never touch compile flags.
struct dep_spec {
    std::string spec;               // version spec; "" = absent (bare name)
    std::vector<std::string> libs;  // non-empty → synthesized link channel
    // Vcpkg FEATURES, mirrored from vcpkg's own manifest object form
    // ({"name": ..., "features": [...]}). Evidence: libavif gates aom/dav1d/svt
    // behind optional features with NO default-features — a bare "*" installs
    // zero AV1 decoders. Empty = absent: a legal no-op,
    // unlike an empty libs claim, which is a contradiction.
    std::vector<std::string> features;
    // The polymorphic source. kind "" = the vcpkg channel (spec/libs/
    // features above); "path" | "git" | "registry" = an external vcpm
    // package source. Kinds are mutually exclusive at parse time; a source
    // kind may NOT combine with libs/features (the no-pkg-config channel
    // belongs to the vcpkg channel alone).
    std::string source_kind;    // "", "path", "git", "registry"
    std::string source_path;    // kind "path": the package directory
    std::string source_git;     // kind "git": the repository URL
    std::string source_pin;     // kinds git/registry: the tag/rev pin; "" = none
    // WHICH wire key produced source_pin. The pin hierarchy in
    // resolve_git_deps needs the distinction: a "rev" pin is immutable commit
    // intent and OVERRIDES the lock; a "tag" pin is movable and DEFERS to it.
    // The parser records the truth at the point where it sees the key.
    bool source_pin_is_tag = false;
    std::string source_registry;// kind "registry": the declared registry name
    std::string source_package; // kind "registry": the package name in it
    // THE SCOPE MEMBER — a dep carries an open-vocabulary scope (dev/ci/qa/
    // staging/whatever — ANY non-empty string). Empty = unscoped =
    // production = GATED (the safe default). The licensePolicy exempts WHICH
    // scopes it likes (ignoreDevDeps / ignoreScopes); an unscoped dep is
    // NEVER exempt. Scope is gate/SBOM metadata — install/build behavior is
    // untouched (a scoped dep still resolves and builds).
    std::string scope;
    // THE PREBUILT BINARY SOURCE (kind "prebuilt") — a platform-specific
    // release archive fetched + SHA-256-verified instead of compiled from
    // source. The URL template substitutes {{os}}/{{arch}}/{{triple}}/
    // {{version}}; sha256 is a single digest (string) or a per-platform map
    // (object) — MANDATORY unless insecureAllowUnverified opts out. The
    // layout fields (includeSubpath/libSubpath/libsPosix/libsWindows/
    // stripComponents) feed the SDK flag lane; envOverride lets a local
    // build bypass the download entirely.
    std::string prebuilt_url;
    std::string prebuilt_version;
    std::string prebuilt_sha256;
    std::map<std::string, std::string> prebuilt_sha256_map;
    bool prebuilt_has_sha256 = false;
    bool prebuilt_insecure = false;
    std::string prebuilt_include_subpath;
    std::string prebuilt_lib_subpath;
    std::vector<std::string> prebuilt_libs_posix;
    std::vector<std::string> prebuilt_libs_windows;
    int prebuilt_strip_components = -1;
    std::string prebuilt_env_override;
};

// THE DEP-VALUE KEYWORD LAW — the string "sdk" is a channel
// selector wherever a dep value rides: the dep name IS the sdks key (a
// reference; a dangling reference dies at parse time, the registry law's
// own posture). Every string dep value position (top-level deps, target
// deps object, when-block deps fold) routes through this ONE birth point —
// the law cannot drift between positions. Other strings are the vcpkg
// channel, unchanged. Default-constructed: no aggregate-init
// warnings, no missing-field-initializer noise in the census.
inline dep_spec dep_spec_from_wire_string(const std::string& value) {
    dep_spec d;
    if (value == "sdk")
        d.source_kind = "sdk";
    else
        d.spec = value;
    return d;
}

// A declared registry entry. kind "vcpm-git" → url required; kind
// "vcpkg" → repository required, baseline/packages optional. The map is a
// closed schema: unknown kinds and unknown members die at parse time.
struct registry_decl {
    std::string kind;                       // "vcpm-git" | "vcpkg"
    std::string url;                          // vcpm-git: base URL
    std::string repository;                     // vcpkg: registry git URL
    std::string baseline;                       // vcpkg: baseline commit (opt)
    std::vector<std::string> packages;           // vcpkg: package globs (opt)
};

// A vendor SDK locator — one entry of the top-level "sdks" block. A dep
// value "sdk" is a REFERENCE: the dep name IS the sdks key. The
// independent block exists so when-instances can selectively bind a given
// SDK — the When-block deps fold makes that composition free. Members are
// all optional. CAMELCASE LAW governs the wire (include_subpath et al. die
// as unknown members — the spec example's snake_case spellings are repaired
// there).
struct sdk_spec {
    // Ordered env-var names: the FIRST one set (non-empty value) defines
    // the SDK root. Empty = absent (a locator may declare env later, as
    // its failing tests demand).
    std::vector<std::string> env;
    // Root-relative paths: <root>/<include_subpath> rides the include
    // path; <root>/<lib_subpath> rides the link search path. Empty =
    // absent (no flag for that dimension — provenance over folklore).
    std::string include_subpath;
    std::string lib_subpath;
    // Bare lib names (the resolver owns the -l prefix — the dep libs law).
    // libs_posix is the HOST-OS selection today.
    std::vector<std::string> libs_posix;
    // The WINDOWS lib pair: the platform's OWN words select the pair — a
    // windows identity (uname lowered, or the axis profile when the axis is
    // live) takes libs_windows; every other identity takes libs_posix.
    // Absent pair = no flags (honest, the empty-member law).
    std::vector<std::string> libs_windows;
    // The pkg-config FALLBACK name — a STRING: the pkg-config package name;
    // explicit provenance, the vendor's .pc name may differ from our locator
    // key. Used ONLY when the env list finds no root:
    // `pkg-config --cflags/--libs <name>` supplies the flags (the channel
    // law: flags from pkg-config, never filename archaeology). Empty =
    // absent. Unprobeable (pkg-config absent) or unsatisfiable (query fails)
    // → honest DEATH naming the package — a silent no-flag degrade is a
    // ninja mystery, and mysteries die at build time, not parse time.
    std::string pkg_config_fallback;
    // The SDK's declared LICENSE — an optional SPDX string the
    // locator MAY carry. The evidence extractor's SDK channel reads THIS
    // (there is no installed SPDX document for a vendor SDK; the locator's
    // declaration IS the evidence). Empty = absent (the extractor degrades
    // to NOASSERTION — the honor law). Present-but-empty dies at parse (the
    // closed-schema non-empty law, the pkgConfigFallback precedent).
    std::string license;
};

// One entry of the top-level "config" block — a machine-local setting
// (an SDK path, an env var — VULKAN_SDK, VITASDK, a console SDK) that cannot
// be committed to vcpm.json. The closed member set: env, prompt, type
// (required); required, default (optional). The type is a CLOSED enum:
// path | string | bool. CAMELCASE LAW governs the wire; the C++ members are
// snake_case, and "default" is a C++ keyword so the member is default_value.
// The resolution loader (env > .vcpmrc > default > prompt/fail)
// lives in config.hpp.
struct config_entry {
    std::string env;            // the env var name (required, non-empty)
    std::string prompt;         // the interactive prompt text (required)
    std::string type;           // path | string | bool (required, closed enum)
    bool required = false;      // must the key resolve (else fail-fast)?
    std::string default_value;  // the fallback (~ expands on path types);
                                // empty = absent
};

// THE LICENSE POLICY block — the closed rule set the compliance gate
// (and the `vcpm add` pre-check) evaluates across the full transitive
// closure. Closed member set: allow (glob array), deny (glob array),
// allowUnknown (bool), ignoreDevDeps (bool). An unknown member dies at parse
// naming the offender (the exports precedent — the schema refuses to
// launder the unknown). has_policy distinguishes ABSENT from PRESENT-BUT-EMPTY:
// the empty object {} is legal and meaningful (a policy that gates nothing),
// while an absent field means no policy was declared at all.
struct license_policy_block {
    bool has_policy = false;        // false = the field is absent
    std::vector<std::string> allow; // glob patterns of permitted SPDX ids
    std::vector<std::string> deny;  // glob patterns of forbidden SPDX ids
    // Absent = true: a policy that says NOTHING about unknown licenses does not
    // forbid them — the gate fails only on an explicit deny match, or on an
    // unknown license when allowUnknown is explicitly false (the spec's example
    // opts into that strictness).
    bool allowUnknown = true;
    // Absent = false: dev/test-scoped deps are gated by default; this flag is
    // the explicit opt-out. (Scope tagging keeps dev deps honest in the SBOM;
    // the policy still sees them unless told to ignore them.)
    bool ignoreDevDeps = false;
    // THE FLEXIBLE EXEMPTION LIST — scope is an open vocabulary (dev/ci/qa/
    // staging/whatever), and the policy exempts WHICH scopes it likes. Each
    // entry is a scope name; a dep carrying that scope is skipped by the
    // gate. ignoreDevDeps stays the "dev" shorthand (exempting scope "dev");
    // an UNscoped dep is NEVER exempt (production is always gated).
    std::vector<std::string> ignoreScopes;
};

struct model {
    std::string name;
    // The project's own version, optional. The .pc export stamps it
    // (pkgconf 3.x REQUIRES a Version: field — a Version-less .pc is skipped
    // as invalid); absent = undeclared, and the .pc fallback stamps 0.0.0
    // (the semver convention for "no version yet").
    std::string version;
    // The project's OWN SPDX license expression, optional. Emitted
    // into the .pc file and the SBOM root component metadata. Empty =
    // undeclared. (The full SPDX grammar is the evidence-extractor's concern;
    // the wire shape is just a string.)
    std::string license;
    // The closed license policy block (optional). has_policy marks
    // field presence; the empty object is a legal, meaningful policy.
    license_policy_block license_policy;
    // The favoriteColor easter egg. Documentation: "this allows you to
    // select your project's favorite color, used in ? and also ?" — the
    // question marks are ON PURPOSE. THE ONLY manifest member whose product
    // value is whimsy: the build NEVER reads it; `vcpm test`'s victory lap
    // wears it on a TTY, and `vcpm colors` spotlights it. Empty = undeclared.
    std::string favorite_color;
    std::string std_value;  // empty = absent; domain: c++17|c++20|c++23
    bool warnings = false;  // absent/false = no warning flags imposed
    int optimize = -1;      // -1 = absent (toolchain default); domain: 0..3
    // The BUILD PROFILE: debug, release, relwithdebinfo, size. Semantics in,
    // flags out: the emitter translates (debug→-O0 -g, release→-O3 -DNDEBUG,
    // relwithdebinfo→-O2 -g, size→-Os) and the tree RELOCATES (.build/<profile>
    // native, .build/<triple>/<profile> under the axis). Mutually exclusive
    // with "optimize" at parse (one meaning, one source). Empty = absent
    // (today's .build unchanged).
    std::string profile;
    // Top-level preprocessor defines, in declaration order. Every entry
    // rides EVERY app/lib/test compile edge as -D<entry> (the emitter
    // translates; MSVC gets /D). Custom targets never see them — a custom
    // command is the user's own command line. The dogfood evidence: this
    // repo's json.hpp #errors without JSON_DIAGNOSTIC_POSITIONS=1, so the
    // self-build demands this field.
    std::vector<std::string> defines;
    // The optional configure-probe block — the measurement, not the
    // gate. Absent means no probes; the block never appears uninvited.
    bool has_probes = false;
    probe_block probes;
    // Probes lowered from path deps, in merge order (deterministic). The
    // root's own probes block stays untouched; each dep's block rides here
    // under its package name (the dep_probe channel — see resolution.cpp's
    // merge_one record site and build.cpp's run_dep_probes).
    std::vector<dep_probe> dep_probes;
    std::vector<target> targets; // sorted by name (nlohmann objects are ordered maps; the emitter depends on deterministic order)
    std::map<std::string, std::string> scripts; // sorted
    std::map<std::string, dep_spec> deps;   // sorted (external, vcpkg;
                                             // polymorphic sources)
    // Declared registries (name → entry). Sorted by name; empty =
    // none declared. A dep naming an undeclared registry dies at parse time.
    std::map<std::string, registry_decl> registries;
    // The vendor SDK locator registry (name → locator). Sorted by
    // name; empty = none declared. A dep value "sdk" naming an undeclared
    // SDK dies at parse time (the registry law's own posture).
    std::map<std::string, sdk_spec> sdks;

    // The local-environment config registry (name -> entry).
    // Sorted by name; empty = none declared. Machine-local settings (SDK
    // paths, env vars) that cannot be committed to vcpm.json; the closed
    // schema is validated HERE, the resolution loader (env > .vcpmrc >
    // default > prompt/fail) lives in config.hpp.
    std::map<std::string, config_entry> config;

    // The project's declared host requirements (systemDependencies),
    // in declaration order. Capability form = empty packages; object form =
    // pm-key -> package-name map. Closed: unknown capability names and unknown
    // PM keys die at parse time, like every other field.
    std::vector<vcpm::hostdeps::sysdep> system_dependencies;
    // Declared plugins, in declaration order. Names are unique (the parser
    // enforces it); a target whose type is not app|lib|test|custom MUST name
    // one of them.
    std::vector<plugin_decl> plugins;
    // The optional install block — the shipping manifest within the
    // manifest. Closed shape {targets, assets}; ABSENT means nothing declared,
    // and a bare `vcpm install` keeps its deps-only contract (staging fires
    // only on explicit intent). Every listed target name is checked at parse
    // time to be a declared app|lib target: tests don't ship, ghosts don't exist.
    bool has_install = false;
    std::vector<std::string> install_targets;   // names of app|lib targets
    std::vector<install_asset> install_assets;  // {from glob, to dir}
};

struct validation_result {
    bool ok = false;
    std::vector<json::error> errors;
    model manifest;
};

namespace detail {

inline bool is_target_type(std::string_view type) {
    return type == "app" || type == "lib" || type == "test" || type == "custom";
}

inline bool is_std_value(std::string_view std_value) {
    return std_value == "c++17" || std_value == "c++20" || std_value == "c++23";
}

inline bool is_linkage_value(std::string_view linkage) {
    return linkage == "static" || linkage == "shared";
}

// The source-language override domain. Closed today ("c" | "cxx"); the
// shape is extensible — a future versioned value ("c++20"-style) widens the
// set without reshaping the field.
inline bool is_lang_value(std::string_view lang) {
    return lang == "c" || lang == "cxx";
}

// The shared-version domain: exactly three dot-separated non-negative
// integer components (X.Y.Z — the VERSION shape; the file name is the
// version). "1..3" dies (an empty component is not a number); "1.2.3.4"
// dies (the shape is closed).
inline bool is_shared_version(std::string_view v) {
    if (v.empty()) return false;
    size_t parts = 0, pos = 0;
    while (true) {
        const size_t dot = v.find('.', pos);
        const std::string_view comp =
            v.substr(pos, dot == std::string_view::npos
                              ? std::string_view::npos
                              : dot - pos);
        if (comp.empty()) return false;
        for (const char c : comp)
            if (c < '0' || c > '9') return false;
        if (++parts > 3) return false; // early out: "1.2.3.4" and beyond
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    return parts == 3;
}

// The soname domain: the ABI number — digits only, non-empty.
inline bool is_soname_number(std::string_view s) {
    if (s.empty()) return false;
    for (const char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

// The SONAME derivation — the one law the emitter and the stager share:
// the declared soname override wins; else the major of shared_version.
// Empty result = unversioned (there is no soname to declare).
inline std::string shared_soname(const target& t) {
    if (t.shared_version.empty()) return {};
    if (!t.soname.empty()) return "lib" + t.name + ".so." + t.soname;
    const size_t dot = t.shared_version.find('.');
    return "lib" + t.name + ".so." + t.shared_version.substr(0, dot);
}

inline bool is_profile_value(std::string_view profile) {
    return profile == "debug" || profile == "release" ||
           profile == "relwithdebinfo" || profile == "size";
}

inline bool is_known_top_level(std::string_view key) {
    return key == "name" || key == "version" || key == "std" ||
           key == "warnings" || key == "optimize" || key == "profile" ||
           key == "defines" || key == "license" || key == "licensePolicy" ||
           key == "deps" || key == "sdks" || key == "targets" ||
           key == "scripts" || key == "systemDependencies" ||
           key == "plugins" ||
           key == "install" || key == "registries" || key == "probes" ||
           key == "config" ||
           // The easter egg — exempt from the sprawl law BY NAME; see the
           // model's favorite_color comment.
           key == "favoriteColor";
}

inline bool is_known_target_field(std::string_view key) {
    return key == "type" || key == "src" || key == "deps" ||
           key == "includeDirs" || key == "publicIncludeDirs" ||
           key == "linkage" || key == "lang" || key == "pch" || key == "unity" ||
           key == "modules" || key == "asmFlags" || key == "nasmFormat" ||
           key == "optimize" || key == "exports" ||
           key == "sharedVersion" || key == "soname" ||
           key == "cmd" || key == "inputs" ||
           key == "outputs" || key == "after" || key == "defines" ||
           key == "when";
}

// THE LINKER-SYMBOL LAW — the closed identifier shape of an export
// name: [A-Za-z_][A-Za-z0-9_$]*. "$" rides the TAIL only (GCC/Clang allow
// it there; a leading "$" is not an identifier). The shape is the defense
// against version-script INJECTION: "foo; local: *" is a directive smuggled
// as a name, and a name that is not a name dies at parse — the schema
// refuses to launder linker syntax through a JSON string.
inline bool is_linker_symbol_name(std::string_view s) {
    if (s.empty()) return false;
    if (!(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_'))
        return false;
    for (char c : s)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' ||
              c == '$'))
            return false;
    return true;
}

} // namespace detail

// Parse + schema-validate a manifest in one total call. Never throws.
// `nested` = this is an EXTERNAL package's own manifest (a path/git dep),
// not the root's: the registry-DECLARATION law is the root's jurisdiction
// (a nested manifest may not declare registries — it REFERENCES the root's
// table, resolved at merge time). Everything else — the package-required
// law, the vcpkg-pin law — applies at every depth.
inline validation_result validate(std::string_view text, std::string_view origin,
                                  bool nested = false) {
    (void)origin; // the CLI owns the name in its diagnostics
    validation_result vr;
    auto parsed = json::parse(text, origin);
    if (!parsed.ok) {
        // Syntax died: the diagnostics ARE the report. No schema to walk.
        vr.errors = std::move(parsed.errors);
        return vr;
    }
    const nlohmann::json& v = parsed.value;
    const std::string src_text(text);

    // Positions come from the parser itself: JSON_DIAGNOSTIC_POSITIONS gives
    // every value a 0-based byte offset; locate() turns it into line:col.
    auto diagnose = [&](const nlohmann::json& at, std::string message) {
        json::error e;
        e.message = std::move(message);
        std::size_t line = 1, col = 1;
        json::detail::locate(src_text, at.start_pos(), line, col);
        e.line = line;
        e.col = col;
        vr.errors.push_back(std::move(e));
    };

    if (!v.is_object()) {
        diagnose(v, "manifest must be a JSON object");
        return vr;
    }

    // Closed top-level schema: unknown fields die here, not in ninja.
    for (auto it = v.begin(); it != v.end(); ++it) {
        if (!detail::is_known_top_level(it.key())) {
            diagnose(it.value(),
                     "unknown field \"" + std::string(it.key()) +
                         "\" (top-level fields: name, version, std, warnings, optimize, profile, defines, license, licensePolicy, deps, sdks, targets, scripts, systemDependencies, plugins, install, registries, probes, config, favoriteColor)");
        }
    }

    // Plugins — an array of non-empty strings. Bare entries bind the type
    // of the same name to the PATH executable vcpm-plugin-<name>; path entries
    // ('/' or leading '.') bind the basename minus the "vcpm-plugin-" prefix.
    // Derived names are the binding; duplicates die HERE, at parse time, not as
    // a runtime mystery. Parsed before targets regardless of document order:
    // the type-binding check needs the full set.
    if (v.contains("plugins")) {
        const auto& pl = v["plugins"];
        if (!pl.is_array()) {
            diagnose(pl, "field \"plugins\" must be an array of strings");
        } else {
            std::map<std::string, std::string> seen; // name -> first entry
            for (const auto& el : pl) {
                if (!el.is_string()) {
                    diagnose(el, "field \"plugins\" entries must be strings");
                    continue;
                }
                const std::string entry = el.get<std::string>();
                if (entry.empty()) {
                    diagnose(el, "field \"plugins\" entries must be non-empty");
                    continue;
                }
                plugin_decl decl;
                decl.entry = entry;
                decl.path_form =
                    entry.find('/') != std::string::npos || entry[0] == '.';
                if (decl.path_form) {
                    const size_t slash = entry.find_last_of('/');
                    const std::string base =
                        slash == std::string::npos ? entry
                                                   : entry.substr(slash + 1);
                    const std::string prefix = "vcpm-plugin-";
                    decl.name = base.rfind(prefix, 0) == 0 ? base.substr(prefix.size())
                                                           : base;
                    if (decl.name.empty()) {
                        diagnose(el, "plugin entry \"" + entry +
                                         "\" derives an empty name; a path entry"
                                         " must be a file, optionally prefixed"
                                         " \"vcpm-plugin-\"");
                        continue;
                    }
                } else {
                    decl.name = entry;
                }
                auto dup = seen.find(decl.name);
                if (dup != seen.end()) {
                    diagnose(el, "plugin \"" + decl.name +
                                    "\" is declared twice (entries \"" +
                                    dup->second + "\", \"" + entry + "\")");
                    continue;
                }
                seen.emplace(decl.name, entry);
                vr.manifest.plugins.push_back(std::move(decl));
            }
        }
    }

    // Semantic compiler options: their value domains are pinned — meaning
    // in, flags out; the emitter translates, the manifest never sees raw flags.
    if (v.contains("std")) {
        if (!v["std"].is_string()) {
            diagnose(v["std"], "field \"std\" must be a string");
        } else if (!detail::is_std_value(v["std"].get<std::string>())) {
            diagnose(v["std"], "field \"std\" must be one of: c++17, c++20, c++23");
        } else {
            vr.manifest.std_value = v["std"].get<std::string>();
        }
    }
    if (v.contains("warnings")) {
        if (!v["warnings"].is_boolean()) {
            diagnose(v["warnings"], "field \"warnings\" must be a bool");
        } else {
            vr.manifest.warnings = v["warnings"].get<bool>();
        }
    }
    if (v.contains("optimize")) {
        if (!v["optimize"].is_number_integer()) {
            diagnose(v["optimize"], "field \"optimize\" must be an integer");
        } else {
            const long long level = v["optimize"].get<long long>();
            if (level < 0 || level > 3) {
                diagnose(v["optimize"], "field \"optimize\" must be in 0..3");
            } else {
                vr.manifest.optimize = static_cast<int>(level);
            }
        }
    }
    // Profile — the build profile. The
    // exclusivity check rides FIRST: profile and optimize declare the SAME
    // meaning (the optimization/debugging posture) through two different
    // shapes, and one meaning gets one source. The domain dies echoing the
    // value (a precise diagnostic names the offender, not just the rule).
    if (v.contains("profile")) {
        if (v.contains("optimize")) {
            diagnose(v["profile"],
                     "fields \"profile\" and \"optimize\" are mutually "
                     "exclusive (one meaning, one source — declare one)");
        } else if (!v["profile"].is_string()) {
            diagnose(v["profile"], "field \"profile\" must be a string");
        } else if (!detail::is_profile_value(
                       v["profile"].get<std::string>())) {
            const std::string got = v["profile"].get<std::string>();
            diagnose(v["profile"],
                     "field \"profile\" must be one of: debug, release, "
                     "relwithdebinfo, size (got \"" + got + "\")");
        } else {
            vr.manifest.profile = v["profile"].get<std::string>();
        }
    }

    // Defines — an array of non-empty strings. Every entry rides EVERY
    // app/lib/test compile edge as -D<entry> (the emitter translates; MSVC
    // gets /D). A custom target's command is the user's own command line:
    // defines never touch it. Entries are RAW macro definitions — there is no
    // semantic domain to translate (a define is not a compiler knob like
    // std/warnings/optimize; it is the project's own preprocessor vocabulary,
    // and the manifest is the only honest place to declare it).
    if (v.contains("defines")) {
        const auto& df = v["defines"];
        if (!df.is_array()) {
            diagnose(df, "field \"defines\" must be an array of strings");
        } else {
            for (const auto& el : df) {
                if (!el.is_string()) {
                    diagnose(el, "field \"defines\" entries must be strings");
                } else if (el.get<std::string>().empty()) {
                    diagnose(el, "field \"defines\" entries must be non-empty");
                } else {
                    vr.manifest.defines.push_back(el.get<std::string>());
                }
            }
        }
    }

    // Probes — the declarative configure measurement. Closed shape
    // {header, checks}; every death below is a wire-shape law pinned by
    // test_library_interop: unknown block member, non-object probes,
    // missing/empty header name, non-array checks, unknown check member,
    // missing define, two probe kinds in one check, zero kinds in one check.
    if (v.contains("probes")) {
        const auto& pv = v["probes"];
        if (!pv.is_object()) {
            diagnose(pv, "field \"probes\" must be an object {header, checks}");
        } else {
            vr.manifest.has_probes = true;
            for (auto pit = pv.begin(); pit != pv.end(); ++pit) {
                if (pit.key() != std::string("header") &&
                    pit.key() != std::string("checks")) {
                    diagnose(pit.value(),
                             "unknown field \"" + std::string(pit.key()) +
                                 "\" in \"probes\" block (block fields: header, checks)");
                }
            }
            // header: the generated header's NAME — required, non-empty.
            if (!pv.contains("header")) {
                diagnose(pv, "missing required field \"header\" in \"probes\" block");
            } else if (!pv["header"].is_string() ||
                       pv["header"].get<std::string>().empty()) {
                diagnose(pv["header"],
                        "field \"header\" in \"probes\" block must be a non-empty string");
            } else {
                vr.manifest.probes.header = pv["header"].get<std::string>();
            }
            // checks: required array of check objects.
            if (!pv.contains("checks")) {
                diagnose(pv, "missing required field \"checks\" in \"probes\" block");
            } else if (!pv["checks"].is_array()) {
                diagnose(pv["checks"],
                        "field \"checks\" in \"probes\" block must be an array");
            } else {
                size_t cidx = 0;
                for (const auto& cv : pv["checks"]) {
                    const std::string where =
                        "probe check probes.checks[" + std::to_string(cidx) +
                        "]";
                    ++cidx;
                    if (!cv.is_object()) {
                        diagnose(cv, where + " must be an object");
                        continue;
                    }
                    probe_check pc;
                    std::string first_kind; // for the two-kinds death (names BOTH)
                    for (auto cit = cv.begin(); cit != cv.end(); ++cit) {
                        const std::string key = cit.key();
                        if (key == "define") {
                            if (!cit.value().is_string() ||
                                cit.value().get<std::string>().empty()) {
                                diagnose(cit.value(),
                                         where + ": \"define\" must be a non-empty string");
                            } else {
                                pc.define = cit.value().get<std::string>();
                            }
                        } else if (key == "hasHeader" ||
                                   key == "hasSymbol" ||
                                   key == "compiles") {
                            if (!cit.value().is_string() ||
                                cit.value().get<std::string>().empty()) {
                                diagnose(cit.value(),
                                         where + ": \"" + key +
                                             "\" must be a non-empty string");
                            } else if (!first_kind.empty()) {
                                diagnose(cit.value(),
                                         where + ": declares two probe kinds (\"" +
                                             first_kind + "\" and \"" + key +
                                             "\"); exactly one kind is required");
                            } else {
                                first_kind = key;
                                if (key == "hasHeader")
                                    pc.has_header = cit.value().get<std::string>();
                                else if (key == "hasSymbol")
                                    pc.has_symbol = cit.value().get<std::string>();
                                else
                                    pc.compiles = cit.value().get<std::string>();
                            }
                        } else if (key == "headers") {
                            if (!cit.value().is_array()) {
                                diagnose(cit.value(),
                                         where + ": \"headers\" must be an array of strings");
                            } else {
                                for (const auto& hv : cit.value()) {
                                    if (!hv.is_string() ||
                                        hv.get<std::string>().empty()) {
                                        diagnose(hv,
                                                 where + ": \"headers\" entries must be non-empty strings");
                                    } else {
                                        pc.headers.push_back(hv.get<std::string>());
                                    }
                                }
                            }
                        } else {
                            diagnose(cit.value(),
                                     where + ": unknown field \"" + key +
                                         "\" (check fields: define, hasHeader, hasSymbol, compiles, headers)");
                        }
                    }
                    if (pc.define.empty()) {
                        diagnose(cv,
                                 where + ": missing required field \"define\"");
                    }
                    if (first_kind.empty() && !pc.define.empty()) {
                        diagnose(cv,
                                 where + ": must declare exactly one probe kind (hasHeader, hasSymbol, compiles)");
                    }
                    vr.manifest.probes.checks.push_back(std::move(pc));
                }
            }
        }
    }

    // name: required string.
    if (!v.contains("name")) {
        diagnose(v, "missing required field \"name\"");
    } else if (!v["name"].is_string()) {
        diagnose(v["name"], "field \"name\" must be a string");
    } else {
        vr.manifest.name = v["name"].get<std::string>();
    }

    // version: optional string. The project's own version; the .pc
    // export stamps it (pkgconf 3.x skips a Version-less .pc as invalid —
    // probed: /usr/bin/pkg-config is pkgconf 3.0.11 on this box). Absent =
    // undeclared; the .pc fallback stamps 0.0.0.
    if (v.contains("version")) {
        if (!v["version"].is_string()) {
            diagnose(v["version"], "field \"version\" must be a string");
        } else {
            vr.manifest.version = v["version"].get<std::string>();
        }
    }

    // License — an optional top-level SPDX expression string. Absent =
    // undeclared (legal). Present-but-not-a-string dies naming the field (the
    // closed-schema law). The full SPDX grammar is the evidence-extractor's
    // concern; the schema shape is a string.
    if (v.contains("license")) {
        if (!v["license"].is_string()) {
            diagnose(v["license"], "field \"license\" must be a string");
        } else {
            vr.manifest.license = v["license"].get<std::string>();
        }
    }

    // favoriteColor — the easter egg (the documentation keeps its question
    // marks ON PURPOSE). Optional; present-but-not-a-string and present-but-
    // empty die HERE with the closed-schema law's vocabulary (whimsy is
    // still typed). The build never reads it — the display lanes do.
    if (v.contains("favoriteColor")) {
        if (!v["favoriteColor"].is_string() ||
            v["favoriteColor"].get<std::string>().empty()) {
            diagnose(v["favoriteColor"],
                     "field \"favoriteColor\" must be a non-empty string");
        } else {
            vr.manifest.favorite_color =
                v["favoriteColor"].get<std::string>();
        }
    }

    // LicensePolicy — an optional object with a CLOSED member set:
    // allow (glob array), deny (glob array), allowUnknown (bool),
    // ignoreDevDeps (bool). Present-but-not-an-object dies naming the field; an
    // UNKNOWN member dies naming the offender (the exports precedent:
    // the schema refuses to launder the unknown); a wrong-typed member dies
    // naming the member. Every allow/deny element is a non-empty string (a glob
    // pattern) — an empty glob is a silent no-op, so it dies too.
    if (v.contains("licensePolicy")) {
        const auto& lp = v["licensePolicy"];
        if (!lp.is_object()) {
            diagnose(lp, "field \"licensePolicy\" must be an object");
        } else {
            vr.manifest.license_policy.has_policy = true;
            for (auto it = lp.begin(); it != lp.end(); ++it) {
                const std::string member = it.key();
                const auto& val = it.value();
                if (member == "allow" || member == "deny") {
                    if (!val.is_array()) {
                        diagnose(val, "field \"licensePolicy\" member \"" +
                                          member +
                                          "\" must be an array of strings");
                    } else {
                        std::vector<std::string>& dst =
                            (member == "allow")
                                ? vr.manifest.license_policy.allow
                                : vr.manifest.license_policy.deny;
                        for (const auto& el : val) {
                            if (!el.is_string()) {
                                diagnose(el, "field \"licensePolicy\" member \"" +
                                                 member +
                                                 "\" entries must be strings");
                                continue;
                            }
                            const std::string glob = el.get<std::string>();
                            if (glob.empty()) {
                                diagnose(el, "field \"licensePolicy\" member \"" +
                                                 member +
                                                 "\" entries must be non-empty");
                                continue;
                            }
                            dst.push_back(glob);
                        }
                    }
                } else if (member == "allowUnknown" ||
                           member == "ignoreDevDeps") {
                    if (!val.is_boolean()) {
                        diagnose(val, "field \"licensePolicy\" member \"" +
                                          member + "\" must be a bool");
                    } else if (member == "allowUnknown") {
                        vr.manifest.license_policy.allowUnknown =
                            val.get<bool>();
                    } else {
                        vr.manifest.license_policy.ignoreDevDeps =
                            val.get<bool>();
                    }
                } else if (member == "ignoreScopes") {
                    // The flexible exemption list — an array of
                    // scope names (non-empty strings; an empty name is a
                    // silent no-op, so it dies).
                    if (!val.is_array()) {
                        diagnose(val, "field \"licensePolicy\" member \"" +
                                          member +
                                          "\" must be an array of strings");
                    } else {
                        for (const auto& el : val) {
                            if (!el.is_string()) {
                                diagnose(el, "field \"licensePolicy\" member \"" +
                                                 member +
                                                 "\" entries must be strings");
                                continue;
                            }
                            const std::string scope_name = el.get<std::string>();
                            if (scope_name.empty()) {
                                diagnose(el, "field \"licensePolicy\" member \"" +
                                                 member +
                                                 "\" entries must be non-empty");
                                continue;
                            }
                            vr.manifest.license_policy.ignoreScopes.push_back(
                                scope_name);
                        }
                    }
                } else {
                    diagnose(val, "unknown field \"licensePolicy\" member \"" +
                                      member +
                                      "\" (members: allow, deny, allowUnknown, ignoreDevDeps, ignoreScopes)");
                }
            }
        }
    }

    // Sdks — the vendor SDK locator registry. Closed shape per locator: env
    // (array of non-empty strings), includeSubpath/libSubpath (non-empty
    // strings), libsPosix (array of non-empty strings). Unknown locator
    // members die HERE naming the field (the closed-schema law, probes-block
    // precedent). The dep value "sdk" is the reference keyword —
    // dep_spec_from_wire_string is its ONE birth point; the post-walk sweep
    // binds references to declarations (a dangling reference dies at parse time).
    if (v.contains("sdks")) {
        const auto& sv = v["sdks"];
        if (!sv.is_object()) {
            diagnose(sv, "field \"sdks\" must be an object (name -> locator)");
        } else {
            for (auto sit = sv.begin(); sit != sv.end(); ++sit) {
                const std::string sname = sit.key();
                const std::string where = "sdk \"" + sname + "\"";
                const auto& lv = sit.value();
                if (!lv.is_object()) {
                    diagnose(lv, where + " locator must be an object");
                    continue;
                }
                sdk_spec spec;
                for (auto lit = lv.begin(); lit != lv.end(); ++lit) {
                    const std::string key = lit.key();
                    if (key == "env" || key == "libsPosix" ||
                        key == "libsWindows") {
                        // Arrays of non-empty strings; declaration order is
                        // semantic (env: probe order; libs: link order — the
                        // dep libs law: the resolver owns the -l prefix).
                        if (!lit.value().is_array()) {
                            diagnose(lit.value(),
                                     where + ": \"" + key +
                                         "\" must be an array of strings");
                        } else {
                            std::vector<std::string>& into =
                                (key == "env")
                                    ? spec.env
                                    : (key == "libsPosix")
                                        ? spec.libs_posix
                                        : spec.libs_windows;
                            for (const auto& el : lit.value()) {
                                if (!el.is_string() ||
                                    el.get<std::string>().empty()) {
                                    diagnose(el, where + ": \"" + key +
                                                    "\" elements must be non-empty strings");
                                } else {
                                    into.push_back(el.get<std::string>());
                                }
                            }
                        }
                    } else if (key == "includeSubpath" ||
                               key == "libSubpath") {
                        if (!lit.value().is_string() ||
                            lit.value().get<std::string>().empty()) {
                            diagnose(lit.value(),
                                     where + ": \"" + key +
                                         "\" must be a non-empty string");
                        } else {
                            if (key == "includeSubpath")
                                spec.include_subpath =
                                    lit.value().get<std::string>();
                            else
                                spec.lib_subpath =
                                    lit.value().get<std::string>();
                        }
                    } else if (key == "pkgConfigFallback") {
                        // A non-empty string or death (the closed-
                        // schema law: present-but-empty is a contradiction).
                        if (!lit.value().is_string() ||
                            lit.value().get<std::string>().empty()) {
                            diagnose(lit.value(),
                                     where + ": \"pkgConfigFallback\" must be"
                                     " a non-empty string");
                        } else {
                            spec.pkg_config_fallback =
                                lit.value().get<std::string>();
                        }
                    } else if (key == "license") {
                        // The SDK's declared license — a non-empty
                        // string or death (the closed-schema non-empty law,
                        // the pkgConfigFallback precedent). Absent is legal
                        // (the field is optional); present-but-empty dies.
                        if (!lit.value().is_string() ||
                            lit.value().get<std::string>().empty()) {
                            diagnose(lit.value(),
                                     where + ": \"license\" must be"
                                     " a non-empty string");
                        } else {
                            spec.license = lit.value().get<std::string>();
                        }
                    } else {
                        diagnose(lit.value(),
                                 "unknown field \"" + key + "\" in " + where +
                                     " locator (locator fields: env,"
                                     " includeSubpath, libSubpath,"
                                     " libsPosix, libsWindows,"
                                     " pkgConfigFallback, license)");
                    }
                }
                vr.manifest.sdks[sname] = std::move(spec);
            }
        }
    }

    // The local-environment "config" block — machine-local settings
    // (SDK paths, env vars — VULKAN_SDK, VITASDK, console SDKs) that cannot be
    // committed to vcpm.json and shouldn't pollute a generic .env. Closed
    // member set per entry: env, prompt, type (required); required, default
    // (optional). The type is a CLOSED enum: path | string | bool. Unknown
    // members, invalid types, and missing required members die HERE naming the
    // offender (the closed-schema law, the sdks-locator precedent). The
    // resolution loader (env > .vcpmrc > default > prompt/fail) lives in
    // config.hpp.
    if (v.contains("config")) {
        const auto& cv = v["config"];
        if (!cv.is_object()) {
            diagnose(cv, "field \"config\" must be an object (name -> entry)");
        } else {
            for (auto cit = cv.begin(); cit != cv.end(); ++cit) {
                const std::string cname = cit.key();
                const std::string where = "config \"" + cname + "\"";
                const auto& entry = cit.value();
                if (!entry.is_object()) {
                    diagnose(entry, where + " must be an object");
                    continue;
                }
                config_entry ce;
                bool has_env = false, has_prompt = false, has_type = false;
                for (auto eit = entry.begin(); eit != entry.end(); ++eit) {
                    const std::string key = eit.key();
                    if (key == "env" || key == "prompt" || key == "default") {
                        if (!eit.value().is_string() ||
                            eit.value().get<std::string>().empty()) {
                            diagnose(eit.value(),
                                     where + ": \"" + key +
                                         "\" must be a non-empty string");
                        } else if (key == "env") {
                            ce.env = eit.value().get<std::string>();
                            has_env = true;
                        } else if (key == "prompt") {
                            ce.prompt = eit.value().get<std::string>();
                            has_prompt = true;
                        } else {
                            ce.default_value =
                                eit.value().get<std::string>();
                        }
                    } else if (key == "type") {
                        if (!eit.value().is_string()) {
                            diagnose(eit.value(),
                                     where + ": \"type\" must be a string");
                        } else {
                            const std::string t =
                                eit.value().get<std::string>();
                            if (t != "path" && t != "string" && t != "bool") {
                                diagnose(eit.value(),
                                         where + ": invalid type \"" + t +
                                             "\" (type must be path, string,"
                                             " or bool)");
                            } else {
                                ce.type = t;
                                has_type = true;
                            }
                        }
                    } else if (key == "required") {
                        if (!eit.value().is_boolean()) {
                            diagnose(eit.value(), where +
                                ": \"required\" must be a boolean");
                        } else {
                            ce.required = eit.value().get<bool>();
                        }
                    } else {
                        diagnose(eit.value(),
                                 "unknown field \"" + key + "\" in " + where +
                                     " (config fields: env, prompt, type,"
                                     " required, default)");
                    }
                }
                if (!has_env)
                    diagnose(entry,
                             where + " is missing required member \"env\"");
                if (!has_prompt)
                    diagnose(entry, where +
                        " is missing required member \"prompt\"");
                if (!has_type)
                    diagnose(entry, where +
                        " is missing required member \"type\"");
                vr.manifest.config[cname] = std::move(ce);
            }
        }
    }

    // deps: optional object of dep values (external, vcpkg).
    // A dep value is EITHER a string (version spec; the pkg-config channel,
    // Law) OR an object { "libs": [name, ...] } — the no-pkg-config
    // channel for deps that ship no .pc anywhere (yoga is the evidence).
    // Raw flags never leak: libs entries are bare names; the resolver owns
    // the -l prefix.
    if (v.contains("deps")) {
        const auto& d = v["deps"];
        if (!d.is_object()) {
            diagnose(d, "field \"deps\" must be an object (name -> version spec, {\"libs\": [...]}, or {\"features\": [...]})");
        } else {
            for (auto it = d.begin(); it != d.end(); ++it) {
                const auto& dv = it.value();
                if (dv.is_string()) {
                    // The dep-value keyword law — the string "sdk"
                    // is a channel selector in EVERY string-dep position;
                    // the ONE birth point keeps the law from drifting.
                    vr.manifest.deps[it.key()] =
                        dep_spec_from_wire_string(dv.get<std::string>());
                } else if (dv.is_object()) {
                    // Polymorphic dep value — a STRING is the vcpkg
                    // version spec; an OBJECT names a
                    // SOURCE: {"path": ...}, {"git": ..., "tag"|"rev": ...},
                    // or {"registry": ..., "package": ...}. Kinds are
                    // mutually exclusive; libs/features belong to the vcpkg
                    // channel ALONE. Collect the raw claims first (document
                    // order is arbitrary), then adjudicate combinations.
                    dep_spec spec;
                    bool libs_claimed = false;
                    bool has_path = false, has_git = false, has_registry = false;
                    bool has_prebuilt = false; // The prebuilt source kind
                    bool has_tag = false, has_rev = false, has_package = false;
                    bool libs_present = false, features_present = false;
                    bool has_spec = false; // scope needs no adjudication
                    // The prebuilt-only fields live in the PREBUILT
                    // DIALECT — recognized ONLY when this dep object carries
                    // "prebuilt". Elsewhere they die as unknown fields: the
                    // closed-schema law doing the work ({"libs":[...],
                    // "version":...} stays unknown-field — a field nothing
                    // demands in THIS dialect does not exist in it).
                    const bool prebuilt_ctx = dv.contains("prebuilt");
                    for (auto fit = dv.begin(); fit != dv.end(); ++fit) {
                        const std::string field = fit.key();
                        const std::string dep_name = std::string(it.key());
                        if (field == "path" || field == "git" ||
                            field == "registry" || field == "package" ||
                            field == "tag" || field == "rev" ||
                            field == "spec" || field == "scope" ||
                            field == "prebuilt") {
                            if (!fit.value().is_string() ||
                                fit.value().get<std::string>().empty()) {
                                diagnose(fit.value(),
                                         "dep \"" + dep_name + "\" field \"" +
                                             field +
                                             "\" must be a non-empty string");
                                continue;
                            }
                            const auto val = fit.value().get<std::string>();
                            if (field == "path") {
                                has_path = true;
                                spec.source_path = val;
                            } else if (field == "git") {
                                has_git = true;
                                spec.source_git = val;
                            } else if (field == "registry") {
                                has_registry = true;
                                spec.source_registry = val;
                            } else if (field == "package") {
                                has_package = true;
                                spec.source_package = val;
                            } else if (field == "tag") {
                                has_tag = true;
                                spec.source_pin = val;
                                spec.source_pin_is_tag = true; // The hierarchy needs the kind
                            } else if (field == "rev") {
                                has_rev = true;
                                if (!has_tag) {
                                    spec.source_pin = val;
                                    spec.source_pin_is_tag = false;
                                }
                            } else if (field == "spec") {
                                // The version spec in object
                                // clothing — a scoped vcpkg dep keeps its
                                // version. The string form stays the twin.
                                has_spec = true;
                                spec.spec = val;
                            } else if (field == "prebuilt") {
                                has_prebuilt = true;
                                spec.prebuilt_url = val;
                            } else { // scope
                                // The open-vocabulary scope member
                                // (orthogonal — no adjudication; unscoped is
                                // the empty default).
                                spec.scope = val;
                            }
                        } else if (prebuilt_ctx &&
                                   (field == "version" ||
                                    field == "includeSubpath" ||
                                    field == "libSubpath" ||
                                    field == "envOverride")) {
                            // Prebuilt-dialect strings — legal ONLY under
                            // "prebuilt"; elsewhere the unknown-field branch
                            // below claims them (closed schema, per dialect).
                            if (!fit.value().is_string() ||
                                fit.value().get<std::string>().empty()) {
                                diagnose(fit.value(),
                                         "dep \"" + dep_name + "\" field \"" +
                                             field +
                                             "\" must be a non-empty string");
                                continue;
                            }
                            const auto val = fit.value().get<std::string>();
                            if (field == "version") {
                                spec.prebuilt_version = val;
                            } else if (field == "includeSubpath") {
                                spec.prebuilt_include_subpath = val;
                            } else if (field == "libSubpath") {
                                spec.prebuilt_lib_subpath = val;
                            } else {
                                spec.prebuilt_env_override = val;
                            }
                        } else if (field == "sha256" && prebuilt_ctx) {
                            // Sha256 is a string (single archive) or an
                            // object (per-platform map keyed <os>-<arch> /
                            // <triple>). MANDATORY unless insecureAllowUnverified
                            // — adjudicated below.
                            spec.prebuilt_has_sha256 = true;
                            if (fit.value().is_string()) {
                                const auto h = fit.value().get<std::string>();
                                if (h.empty()) {
                                    diagnose(fit.value(),
                                             "dep \"" + dep_name +
                                                 "\" sha256 must be a non-empty "
                                                 "string or a platform map");
                                } else {
                                    spec.prebuilt_sha256 = h;
                                }
                            } else if (fit.value().is_object()) {
                                for (auto hit = fit.value().begin();
                                     hit != fit.value().end(); ++hit) {
                                    if (!hit.value().is_string() ||
                                        hit.value().get<std::string>().empty()) {
                                        diagnose(hit.value(),
                                                 "dep \"" + dep_name +
                                                     "\" sha256 map entries must "
                                                     "be non-empty strings");
                                    } else {
                                        spec.prebuilt_sha256_map[hit.key()] =
                                            hit.value().get<std::string>();
                                    }
                                }
                            } else {
                                diagnose(fit.value(),
                                         "dep \"" + dep_name +
                                             "\" sha256 must be a string or a "
                                             "platform map");
                            }
                        } else if ((field == "libsPosix" ||
                                    field == "libsWindows") &&
                                   prebuilt_ctx) {
                            // Per-platform link lists — the prebuilt
                            // channel's OWN libs (NOT the vcpkg "libs").
                            if (!fit.value().is_array()) {
                                diagnose(fit.value(),
                                         "dep \"" + dep_name + "\" field \"" +
                                             field +
                                             "\" must be an array of strings");
                            } else {
                                std::vector<std::string>& into =
                                    (field == "libsPosix")
                                        ? spec.prebuilt_libs_posix
                                        : spec.prebuilt_libs_windows;
                                for (const auto& e : fit.value()) {
                                    if (!e.is_string()) {
                                        diagnose(e, "dep \"" + dep_name +
                                                        "\" " + field +
                                                        " entries must be strings");
                                    } else {
                                        const auto name = e.get<std::string>();
                                        if (name.empty()) {
                                            diagnose(e, "dep \"" + dep_name +
                                                            "\" " + field +
                                                            " entries must be non-empty");
                                        } else {
                                            into.push_back(name);
                                        }
                                    }
                                }
                            }
                        } else if (field == "stripComponents" && prebuilt_ctx) {
                            // Archive unwrap depth (a non-negative int).
                            if (!fit.value().is_number_integer()) {
                                diagnose(fit.value(),
                                         "dep \"" + dep_name +
                                             "\" stripComponents must be an integer");
                            } else {
                                const int sc = fit.value().get<int>();
                                if (sc < 0) {
                                    diagnose(fit.value(),
                                             "dep \"" + dep_name +
                                                 "\" stripComponents must be >= 0");
                                } else {
                                    spec.prebuilt_strip_components = sc;
                                }
                            }
                        } else if (field == "insecureAllowUnverified" &&
                                   prebuilt_ctx) {
                            // The honest opt-out of the sha256 mandate.
                            if (!fit.value().is_boolean()) {
                                diagnose(fit.value(),
                                         "dep \"" + dep_name +
                                             "\" insecureAllowUnverified must be a boolean");
                            } else {
                                spec.prebuilt_insecure =
                                    fit.value().get<bool>();
                            }
                        } else if (field != "libs" && field != "features") {
                            diagnose(fit.value(),
                                     "dep \"" + dep_name +
                                         "\": unknown field \"" + field +
                                         "\" (dep fields: path, git, tag, rev, registry, package, spec, scope, libs, features, prebuilt, version, sha256, includeSubpath, libSubpath, libsPosix, libsWindows, stripComponents, envOverride, insecureAllowUnverified)");
                        } else if (!fit.value().is_array()) {
                            diagnose(fit.value(),
                                     "dep \"" + std::string(it.key()) +
                                         "\" field \"" + field +
                                         "\" must be an array of strings");
                        } else {
                            std::vector<std::string>& into =
                                (field == "libs") ? spec.libs : spec.features;
                            if (field == "libs") {
                                libs_claimed = true;
                                libs_present = true;
                            } else {
                                features_present = true;
                            }
                            for (const auto& e : fit.value()) {
                                if (!e.is_string()) {
                                    diagnose(e, "dep \"" + std::string(it.key()) +
                                                   "\" " + field +
                                                   " entries must be strings");
                                } else {
                                    const auto name = e.get<std::string>();
                                    if (name.empty()) {
                                        diagnose(e, "dep \"" + std::string(it.key()) +
                                                       "\" " + field +
                                                       " entries must be non-empty");
                                    } else if (field == "libs" && name[0] == '-') {
                                        diagnose(e, "dep \"" + std::string(it.key()) +
                                                       "\" libs entry \"" + name +
                                                       "\" must be a bare library name (no leading -)");
                                    } else {
                                        into.push_back(name);
                                    }
                                }
                            }
                        }
                    }
                    // Combinations adjudicated here — closed schema,
                    // total parser, every contradiction reported.
                    const int kind_count =
                        (has_path ? 1 : 0) + (has_git ? 1 : 0) +
                        (has_registry ? 1 : 0) + (has_prebuilt ? 1 : 0);
                    // The version spec belongs to the vcpkg channel —
                    // a source kind is pinned, not spec'd.
                    if (has_spec && kind_count > 0) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": \"spec\" belongs to the vcpkg "
                                         "channel and cannot combine with a "
                                         "source kind");
                    }
                    if (kind_count > 1) {
                        std::string kinds;
                        auto add_kind = [&kinds](const char* k) {
                            if (!kinds.empty()) kinds += " + ";
                            kinds += k;
                        };
                        if (has_path) add_kind("path");
                        if (has_git) add_kind("git");
                        if (has_registry) add_kind("registry");
                        if (has_prebuilt) add_kind("prebuilt");
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": contradictory source kinds (" +
                                         kinds +
                                         ") — a dep names ONE source");
                    }
                    if (has_tag && has_rev) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": \"tag\" and \"rev\" are "
                                         "contradictory pins — one source, "
                                         "one pin");
                    }
                    if ((has_tag || has_rev) && !has_git && !has_registry) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": \"tag\"/\"rev\" require a "
                                         "\"git\" or \"registry\" source");
                    }
                    if (has_package && !has_registry) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": \"package\" requires a "
                                         "\"registry\" source");
                    }
                    // A prebuilt dep's sha256 is MANDATORY (reproducibility)
                    // unless the honest opt-out is declared. The prebuilt-only
                    // fields need NO such adjudication: the parser recognizes
                    // them only under "prebuilt" (prebuilt_ctx) — elsewhere
                    // they are unknown fields, the closed-schema law doing
                    // the work with no new message for nothing to demand.
                    if (has_prebuilt && !spec.prebuilt_has_sha256 &&
                        !spec.prebuilt_insecure) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": \"sha256\" is mandatory for a "
                                         "prebuilt dep (reproducibility) — "
                                         "declare it, or set "
                                         "\"insecureAllowUnverified\": true "
                                         "to opt out");
                    }
                    if (kind_count > 0 && (libs_present || features_present)) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\": \"libs\"/\"features\" belong to "
                                         "the vcpkg channel and cannot combine "
                                         "with a source kind");
                    }
                    // An empty object is legal — the string form's twin:
                    // bare name, pkg-config channel. A libs claim with
                    // nothing in it is a contradiction: no names to link.
                    if (libs_claimed && spec.libs.empty()) {
                        diagnose(dv, "dep \"" + std::string(it.key()) +
                                         "\" libs claim must be non-empty");
                    }
                    if (has_path)
                        spec.source_kind = "path";
                    else if (has_git)
                        spec.source_kind = "git";
                    else if (has_registry)
                        spec.source_kind = "registry";
                    else if (has_prebuilt)
                        spec.source_kind = "prebuilt";
                    vr.manifest.deps[it.key()] = std::move(spec);
                } else {
                    diagnose(dv, "dep \"" + std::string(it.key()) +
                                    "\" must map to a string version spec, an object {\"libs\": [...], \"features\": [...]}, or a source object {\"path\" | \"git\" | \"registry\" | \"prebuilt\"}");
                }
            }
        }
    }

    // Registries — closed top-level map, name -> {kind, ...}. Kind
    // "vcpm-git" requires url; kind "vcpkg" requires repository (baseline
    // and packages optional). Unknown kinds and unknown members die HERE,
    // at parse time, not as a fetch-time mystery.
    // Registries are a ROOT-LEVEL jurisdiction — a NESTED manifest may
    // not declare one at all; it REFERENCES the root's table (the merger's
    // resolve_nested owns the lookup). The block dies HERE: a nested table
    // the resolver would never read is the silent-failure class.
    if (v.contains("registries")) {
        const auto& reg = v["registries"];
        if (nested) {
            diagnose(reg, "field \"registries\": root-level declaration only — a dependency manifest may not declare one; it references the ROOT's registry table");
        } else if (!reg.is_object()) {
            diagnose(reg, "field \"registries\" must be an object (name -> {\"kind\": \"vcpm-git\" | \"vcpkg\", ...})");
        } else {
            for (auto rit = reg.begin(); rit != reg.end(); ++rit) {
                const std::string rname = rit.key();
                const auto& rv = rit.value();
                if (!rv.is_object()) {
                    diagnose(rv, "registry \"" + rname +
                                    "\" must be an object {\"kind\": ...}");
                    continue;
                }
                std::string kind; // "" = the kind died; members don't cascade
                if (!rv.contains("kind")) {
                    diagnose(rv, "registry \"" + rname +
                                    "\": missing required field \"kind\" (\"vcpm-git\" | \"vcpkg\")");
                } else if (!rv["kind"].is_string()) {
                    diagnose(rv["kind"], "registry \"" + rname +
                                            "\": field \"kind\" must be a string");
                } else {
                    kind = rv["kind"].get<std::string>();
                    if (kind != "vcpm-git" && kind != "vcpkg") {
                        diagnose(rv["kind"], "registry \"" + rname +
                                                "\": unknown kind \"" + kind +
                                                "\" (kinds: vcpm-git, vcpkg)");
                        kind.clear();
                    }
                }
                registry_decl rd;
                rd.kind = kind; // The model must CARRY the kind — the
                                // forwarding resolver dispatches on it, not
                                // on hope. "" = the kind died; no cascade.
                for (auto mit = rv.begin(); mit != rv.end(); ++mit) {
                    const std::string field = mit.key();
                    if (field == "kind") continue;
                    if (kind.empty()) continue; // already dead; no cascade
                    if (kind == "vcpm-git") {
                        if (field != "url") {
                            diagnose(mit.value(), "registry \"" + rname +
                                                     "\": unknown field \"" +
                                                     field +
                                                     "\" (vcpm-git fields: kind, url)");
                        } else if (!mit.value().is_string() ||
                                   mit.value().get<std::string>().empty()) {
                            diagnose(mit.value(), "registry \"" + rname +
                                                     "\": field \"url\" must be a non-empty string");
                        } else {
                            rd.url = mit.value().get<std::string>();
                        }
                    } else { // kind == "vcpkg"
                        if (field == "repository") {
                            if (!mit.value().is_string() ||
                                mit.value().get<std::string>().empty()) {
                                diagnose(mit.value(), "registry \"" + rname +
                                     "\": field \"repository\" must be a non-empty string");
                            } else {
                                rd.repository = mit.value().get<std::string>();
                            }
                        } else if (field == "baseline") {
                            if (!mit.value().is_string() ||
                                mit.value().get<std::string>().empty()) {
                                diagnose(mit.value(), "registry \"" + rname +
                                     "\": field \"baseline\" must be a non-empty string");
                            } else {
                                rd.baseline = mit.value().get<std::string>();
                            }
                        } else if (field == "packages") {
                            if (!mit.value().is_array()) {
                                diagnose(mit.value(), "registry \"" + rname +
                                     "\": field \"packages\" must be an array of strings");
                            } else {
                                for (const auto& el : mit.value()) {
                                    if (!el.is_string() ||
                                        el.get<std::string>().empty()) {
                                        diagnose(el, "registry \"" + rname +
                                            "\": packages entries must be non-empty strings");
                                    } else {
                                        rd.packages.push_back(el.get<std::string>());
                                    }
                                }
                            }
                        } else {
                            diagnose(mit.value(), "registry \"" + rname +
                                 "\": unknown field \"" + field +
                                 "\" (vcpkg fields: kind, repository, baseline, packages)");
                        }
                    }
                }
                if (kind == "vcpm-git" && rd.url.empty()) {
                    diagnose(rv, "vcpm-git registry \"" + rname +
                                    "\" requires a non-empty \"url\"");
                }
                if (kind == "vcpkg" && rd.repository.empty()) {
                    diagnose(rv, "vcpkg registry \"" + rname +
                                    "\" requires a non-empty \"repository\"");
                }
                vr.manifest.registries[rname] = std::move(rd);
            }
        }
    }

    // A dep naming a registry must find it DECLARED. This check runs
    // after both walks, so declaration order in the document is irrelevant.
    // Extends the same post-walk sweep with the two forwarding laws:
    // a registry dep MUST name a package (an address with no destination is
    // dead), and tag/rev is GIT's domain — on a vcpkg-kind registry dep it
    // dies HERE (the vcpkg channel pins VERSIONS, not commits; a silent
    // drop would be the silent-failure class).
    for (auto& [dname, dspec] : vr.manifest.deps) {
        if (dspec.source_kind != "registry") continue;
        const auto reg_it =
            vr.manifest.registries.find(dspec.source_registry);
        if (reg_it == vr.manifest.registries.end()) {
            // A NESTED manifest references the ROOT's registry table
            // (registries are root-level declarations — a nested manifest
            // may not declare one); the existence check is the root's
            // jurisdiction, and the merger's resolve_nested owns the death.
            if (nested) continue;
            std::string known;
            for (const auto& [rname, rd] : vr.manifest.registries) {
                if (!known.empty()) known += ", ";
                known += rname;
            }
            diagnose(v, "dep \"" + dname + "\": registry \"" +
                           dspec.source_registry +
                           "\" is not declared (declared registries: " +
                           (known.empty() ? "<none>" : known) + ")");
            continue;
        }
        if (dspec.source_package.empty()) {
            diagnose(v, "dep \"" + dname +
                           "\": a registry-kind dep must name a \"package\" "
                           "(the destination inside registry \"" +
                           dspec.source_registry + "\")");
        }
        if (!dspec.source_pin.empty() && reg_it->second.kind == "vcpkg") {
            diagnose(v, "dep \"" + dname + "\": \"" +
                           (dspec.source_pin_is_tag ? "tag" : "rev") +
                           "\" is git's domain — a vcpkg-kind registry dep "
                           "pins VERSIONS, not commits; drop the pin");
        }
    }

    // RENAME LAW: a vcpkg-kind registry dep's KEY becomes the
    // package name — the wire carries the package, never the manifest's
    // local alias ("mydep" dies; "fakelib" rides). Renaming at parse time
    // keeps the model, the lock and the wire in ONE truth. Two keys
    // forwarding to ONE package is a contradiction that dies HERE (silent
    // last-wins would be the silent-failure class). vcpm-git registry
    // deps keep their manifest key (the git channel locks by key).
    {
        std::vector<std::pair<std::string, std::string>> renames;
        for (const auto& [dname, dspec] : vr.manifest.deps) {
            if (dspec.source_kind != "registry") continue;
            const auto reg_it =
                vr.manifest.registries.find(dspec.source_registry);
            if (reg_it == vr.manifest.registries.end()) continue; // died above
            if (reg_it->second.kind != "vcpkg") continue;  // vcpm-git keeps key
            if (dspec.source_package.empty()) continue;    // died above
            if (dname == dspec.source_package) continue;   // already the package
            renames.emplace_back(dname, dspec.source_package);
        }
        for (const auto& [old_key, pkg] : renames) {
            const auto old_it = vr.manifest.deps.find(old_key);
            if (old_it == vr.manifest.deps.end()) continue;
            if (vr.manifest.deps.count(pkg) != 0) {
                diagnose(v, "dep \"" + old_key +
                               "\": package \"" + pkg +
                               "\" is already claimed by another dep "
                               "(one package, one name)");
                continue;
            }
            vr.manifest.deps[pkg] = std::move(old_it->second);
            vr.manifest.deps.erase(old_key);
        }
    }

    // systemDependencies: the project's declared host requirements,
    // BEYOND the resolved graph. Closed schema, total: every violation is
    // reported. Two entry shapes:
    //   - string: a knowledge-table capability name; an unknown name dies here.
    //   - object: { "name": label, "<pm>": package, ... } — the name must be
    //     present and non-empty; every other key must be a known package
    //     manager (apt/dnf/pacman/brew/winget) mapping to a non-empty string;
    //     at least one PM key must be present (an entry that can never be
    //     satisfied is a contradiction, like an empty libs claim).
    if (v.contains("systemDependencies")) {
        const auto& sd = v["systemDependencies"];
        if (!sd.is_array()) {
            diagnose(sd, "field \"systemDependencies\" must be an array of "
                        "capability-name strings or {name, <pm>: package} objects");
        } else {
            for (const auto& el : sd) {
                if (el.is_string()) {
                    const auto name = el.get<std::string>();
                    if (!vcpm::hostdeps::is_known_capability(name)) {
                        std::string known;
                        for (const auto& c :
                             vcpm::hostdeps::capability_names()) {
                            if (!known.empty()) known += ", ";
                            known += c;
                        }
                        diagnose(el, "unknown system capability \"" + name +
                                         "\" (known capabilities: " + known +
                                         ")");
                    } else {
                        vr.manifest.system_dependencies.push_back(
                            vcpm::hostdeps::sysdep{name, {}});
                    }
                } else if (el.is_object()) {
                    vcpm::hostdeps::sysdep s;
                    size_t pm_count = 0;
                    for (auto fit = el.begin(); fit != el.end(); ++fit) {
                        const std::string key = fit.key();
                        if (key == "name") {
                            if (!fit.value().is_string()) {
                                diagnose(fit.value(),
                                         "system dependency \"name\" must be a string");
                            } else {
                                const auto nm = fit.value().get<std::string>();
                                if (nm.empty()) {
                                    diagnose(fit.value(),
                                             "system dependency \"name\" must be non-empty");
                                } else {
                                    s.name = nm;
                                }
                            }
                        } else if (vcpm::hostdeps::is_known_pm_key(key)) {
                            if (!fit.value().is_string()) {
                                diagnose(fit.value(),
                                         "system dependency: package manager key \"" +
                                             key + "\" must map to a string");
                            } else {
                                const auto pkg = fit.value().get<std::string>();
                                if (pkg.empty()) {
                                    diagnose(fit.value(),
                                             "system dependency: package manager key \"" +
                                                 key + "\" must map to a non-empty string");
                                } else {
                                    s.packages[key] = pkg;
                                    ++pm_count;
                                }
                            }
                        } else {
                            std::string known;
                            for (const auto& k : vcpm::hostdeps::pm_key_names()) {
                                if (!known.empty()) known += ", ";
                                known += k;
                            }
                            diagnose(fit.value(),
                                     "unknown package manager \"" + key +
                                         "\" in systemDependencies (known: " +
                                         known + ")");
                        }
                    }
                    if (s.name.empty()) {
                        diagnose(el,
                                 "system dependency object must declare a non-empty \"name\"");
                    }
                    if (pm_count == 0) {
                        diagnose(el, "system dependency \"" + s.name +
                                         "\" declares no package-manager mapping "
                                         "(expected at least one of: apt, dnf, "
                                         "pacman, brew, winget)");
                    }
                    vr.manifest.system_dependencies.push_back(std::move(s));
                } else {
                    diagnose(el, "systemDependencies entries must be strings or objects");
                }
            }
        }
    }

    // scripts: optional object of strings.
    if (v.contains("scripts")) {
        const auto& s = v["scripts"];
        if (!s.is_object()) {
            diagnose(s, "field \"scripts\" must be an object (name -> command)");
        } else {
            for (auto it = s.begin(); it != s.end(); ++it) {
                if (!it.value().is_string()) {
                    diagnose(it.value(),
                             "script \"" + std::string(it.key()) +
                                 "\" must be a string");
                } else {
                    vr.manifest.scripts[it.key()] = it.value().get<std::string>();
                }
            }
        }
    }

    // targets: optional object of target objects.
    if (v.contains("targets")) {
        const auto& t = v["targets"];
        if (!t.is_object()) {
            diagnose(t, "field \"targets\" must be an object (name -> target)");
        } else {
            // First pass: collect target names so deps can be checked against
            // reality. Validation recovers: every violation gets reported.
            std::vector<std::string> names;
            for (auto it = t.begin(); it != t.end(); ++it) names.push_back(it.key());

            for (auto it = t.begin(); it != t.end(); ++it) {
                const std::string tname = it.key();
                const auto& tv = it.value();
                if (!tv.is_object()) {
                    diagnose(tv, "target \"" + tname + "\" must be an object");
                    continue;
                }
                target tgt;
                tgt.name = tname;

                // type: required. Built-ins are enum-checked; ANY other type is
                // a plugin type and MUST name a declared plugin (the binding
                // is schema-driven, at parse time). Plugin targets get
                // the open-config treatment below: vcpm forwards the RAW target
                // object as "config" and imposes nothing.
                if (!tv.contains("type")) {
                    diagnose(tv, "target \"" + tname +
                                    "\" is missing required field \"type\"");
                } else if (!tv["type"].is_string()) {
                    diagnose(tv["type"],
                             "target \"" + tname + "\": field \"type\" must be a string");
                } else {
                    const std::string type = tv["type"].get<std::string>();
                    if (!detail::is_target_type(type)) {
                        bool declared = false;
                        for (const auto& decl : vr.manifest.plugins)
                            if (decl.name == type) declared = true;
                        if (declared) {
                            tgt.type = type;
                            tgt.config = tv; // raw passthrough, verbatim
                        } else {
                            diagnose(tv["type"],
                                     "target \"" + tname + "\": invalid type \"" +
                                         type + "\" (built-in types: app, lib, test, custom;" +
                                         " other types must be declared in the top-level" +
                                         " \"plugins\" array)");
                        }
                    } else {
                        tgt.type = type;
                    }
                }

                // Closed target schema — built-in types only. A plugin target's
                // fields are the plugin's business: the gate does not apply.
                const bool builtin_type = detail::is_target_type(tgt.type);
                if (builtin_type) {
                    for (auto fit = tv.begin(); fit != tv.end(); ++fit) {
                        if (!detail::is_known_target_field(fit.key())) {
                            diagnose(fit.value(),
                                     "unknown field \"" + std::string(fit.key()) +
                                         "\" in target \"" + tname +
                                         "\" (target fields: type, src, deps, defines, when, includeDirs, publicIncludeDirs, linkage, lang, pch, unity, modules, asmFlags, nasmFormat, optimize, exports, sharedVersion, soname, cmd, inputs, outputs, after)");
                        }
                    }
                }

                // src / deps / include_dirs / public_include_dirs: arrays of
                // strings. The emitter interprets them.
                auto check_string_array = [&](const char* field,
                                              std::vector<std::string>& into) {
                    if (!tv.contains(field)) return;
                    const auto& arr = tv[field];
                    if (!arr.is_array()) {
                        diagnose(arr, "target field \"" + std::string(field) +
                                          "\" must be an array of strings");
                        return;
                    }
                    for (const auto& el : arr) {
                        if (!el.is_string()) {
                            diagnose(el, "target field \"" + std::string(field) +
                                             "\" elements must be strings");
                        } else {
                            into.push_back(el.get<std::string>());
                        }
                    }
                };
                // `after` is vcpm-generic ordering (universal across all target
                // types, plugin included); the compile channels are built-in-only
                // meaning, so plugin targets skip the shape judgment entirely —
                // open config: the plugin owns its fields.
                check_string_array("after", tgt.after);
                if (builtin_type) {
                    check_string_array("src", tgt.src);
                    // Modules — the module interfaces ride the SAME
                    // string-array channel as src (globs or literal paths,
                    // project-root relative). The emitter expands them.
                    check_string_array("modules", tgt.modules);
                    // AsmFlags — the string-array channel (the
                    // defines precedent: declaration order within the
                    // channel; the emitter appends them to asm edges).
                    check_string_array("asmFlags", tgt.asm_flags);
                    // Target-level "deps" — an array of strings (the
                    // in-project lib channel, the existing law) OR an object
                    // (name -> dep value; the "sdk" keyword is the vendor SDK
                    // channel). Object entries
                    // fold into the project-GLOBAL dep map: external deps are
                    // global in this machine (the ext flags bake once into the
                    // global cxx rule), and FIRST-WINS — the top-level
                    // declaration stands (the merge law). They do NOT ride
                    // tgt.deps: the in-project ghost-dep law is the array's.
                    if (tv.contains("deps") && tv["deps"].is_object()) {
                        const auto& dv = tv["deps"];
                        for (auto dit = dv.begin(); dit != dv.end(); ++dit) {
                            if (!dit.value().is_string()) {
                                diagnose(dit.value(),
                                         "target dep \"" +
                                             std::string(dit.key()) +
                                             "\" value must be a string");
                                continue;
                            }
                            const dep_spec spec =
                                dep_spec_from_wire_string(
                                    dit.value().get<std::string>());
                            if (!vr.manifest.deps.count(dit.key()))
                                vr.manifest.deps[dit.key()] = spec;
                            // THE ASSOCIATION LAW — a target's
                            // sdk-kind declaration is recorded on the TARGET
                            // (unique, declaration order): the fact must
                            // survive the global m.deps fold, or selectivity
                            // dies here and the global bake comes back.
                            // The prebuilt kind rides the SAME lane
                            // (the SDK flag injection lane) — the
                            // association extends.
                            if ((vr.manifest.deps[dit.key()].source_kind ==
                                     "sdk" ||
                                 vr.manifest.deps[dit.key()].source_kind ==
                                     "prebuilt") &&
                                std::find(tgt.sdk_dep_names.begin(),
                                          tgt.sdk_dep_names.end(),
                                          std::string(dit.key())) ==
                                    tgt.sdk_dep_names.end())
                                tgt.sdk_dep_names.push_back(dit.key());
                        }
                    } else {
                        check_string_array("deps", tgt.deps);
                    }
                    check_string_array("defines", tgt.defines);
                    check_string_array("includeDirs", tgt.include_dirs);
                    check_string_array("publicIncludeDirs",
                                       tgt.public_include_dirs);
                }

                // "when" — an array of platform blocks, closed shape,
                // built-in types only (a plugin target's fields are the
                // plugin's business: open config, no shape judgment). Each
                // block: predicates os/arch/triple (arrays of strings) and
                // merge fields src/defines/systemLibs/frameworks (arrays of
                // strings) + deps (object name -> string spec). Unknown block
                // members die HERE — the closed-schema law extends to the
                // conditional axis; nothing leaks silently.
                if (builtin_type && tv.contains("when")) {
                    const auto& wv = tv["when"];
                    if (!wv.is_array()) {
                        diagnose(wv,
                                 "target field \"when\" must be an array of"
                                 " platform blocks");
                    } else {
                        size_t widx = 0;
                        for (const auto& blk : wv) {
                            ++widx;
                            if (!blk.is_object()) {
                                diagnose(blk,
                                         "target field \"when\" block " +
                                             std::to_string(widx) +
                                             " must be an object");
                                continue;
                            }
                            when_block wb;
                            auto check_block_array = [&](
                                         const char* field,
                                         std::vector<std::string>& into) {
                                if (!blk.contains(field)) return;
                                const auto& arr = blk[field];
                                if (!arr.is_array()) {
                                    diagnose(arr, "target field \"when\" block " +
                                                     std::to_string(widx) +
                                                     ": \"" + field +
                                                     "\" must be an array of strings");
                                    return;
                                }
                                for (const auto& el : arr) {
                                    if (!el.is_string()) {
                                        diagnose(el, "target field \"when\" block " +
                                                         std::to_string(widx) +
                                                         ": \"" + field +
                                                         "\" entries must be strings");
                                    } else {
                                        into.push_back(el.get<std::string>());
                                    }
                                }
                            };
                            check_block_array("os", wb.os);
                            check_block_array("arch", wb.arch);
                            check_block_array("triple", wb.triple);
                            check_block_array("src", wb.src);
                            check_block_array("defines", wb.defines);
                            check_block_array("systemLibs", wb.system_libs);
                            // The frameworks merge channel — the
                            // systemLibs precedent (Apple framework names,
                            // -framework on link edges; msvc dies at emit).
                            check_block_array("frameworks", wb.frameworks);
                            // The asm merge channel (the defines
                            // precedent: append into the target's flags).
                            check_block_array("asmFlags", wb.asm_flags);
                            // The exports merge channel — a symbol
                            // name is a symbol name wherever it is declared:
                            // the is_linker_symbol_name law rides the block
                            // too (injection dies HERE, not in the .ver).
                            check_block_array("exports", wb.exports);
                            if (blk.contains("exports") && blk["exports"].is_array()) {
                                for (const auto& el : blk["exports"]) {
                                    if (el.is_string() &&
                                        !detail::is_linker_symbol_name(
                                            el.get<std::string>())) {
                                        diagnose(el, "target field \"when\" block " +
                                                         std::to_string(widx) +
                                                         ": \"exports\" entries must match"
                                                         " [A-Za-z_][A-Za-z0-9_$]*"
                                                         " (got \"" +
                                                             el.get<std::string>() +
                                                             "\")");
                                    }
                                }
                            }
                            // deps: an object of name -> string spec (the
                            // vcpkg-channel form). Source-form deps inside
                            // when blocks are a future law — a future failing
                            // test demands them, not this one.
                            if (blk.contains("deps")) {
                                const auto& dv = blk["deps"];
                                if (!dv.is_object()) {
                                    diagnose(dv, "target field \"when\" block " +
                                                     std::to_string(widx) +
                                                     ": \"deps\" must be an object"
                                                     " (name -> version spec)");
                                } else {
                                    for (auto kit = dv.begin();
                                         kit != dv.end(); ++kit) {
                                        if (!kit.value().is_string()) {
                                            diagnose(kit.value(),
                                                     "target field \"when\" block " +
                                                         std::to_string(widx) +
                                                         ": \"deps\" values must be"
                                                         " strings");
                                        } else {
                                            wb.deps.emplace_back(
                                                kit.key(),
                                                kit.value().get<std::string>());
                                        }
                                    }
                                }
                            }
                            for (auto fit = blk.begin(); fit != blk.end(); ++fit) {
                                const std::string key = fit.key();
                                if (key == "os" || key == "arch" ||
                                    key == "triple" || key == "src" ||
                                    key == "defines" || key == "deps" ||
                                    key == "systemLibs" ||
                                    key == "frameworks" ||
                                    key == "asmFlags" || key == "exports")
                                    continue;
                                diagnose(fit.value(),
                                         "unknown field \"" + key + "\" in \"when\" block " +
                                             std::to_string(widx) + " of target \"" +
                                             tname + "\" (block fields: os, arch,"
                                             " triple, src, defines, deps, systemLibs,"
                                             " frameworks, asmFlags, exports)");
                            }
                            tgt.when.push_back(std::move(wb));
                        }
                    }
                }

                // Custom channels: cmd (string), inputs/outputs (string
                // arrays). Shapes are checked here; type-appropriateness and the
                // custom law are enforced just below. Built-in types only — a
                // plugin target's cmd/inputs/outputs are config passthrough.
                if (builtin_type && tv.contains("cmd")) {
                    if (!tv["cmd"].is_string()) {
                        diagnose(tv["cmd"],
                                 "target field \"cmd\" must be a string");
                    } else {
                        tgt.cmd = tv["cmd"].get<std::string>();
                    }
                }
                if (builtin_type) {
                    check_string_array("inputs", tgt.inputs);
                    check_string_array("outputs", tgt.outputs);
                }

                // linkage: lib-only semantic, domain static|shared. Built-in
                // types only (a plugin target's linkage is config passthrough).
                if (builtin_type && tv.contains("linkage")) {
                    if (!tv["linkage"].is_string()) {
                        diagnose(tv["linkage"],
                                 "target field \"linkage\" must be a string");
                    } else {
                        const std::string linkage = tv["linkage"].get<std::string>();
                        if (!detail::is_linkage_value(linkage)) {
                            diagnose(tv["linkage"],
                                     "target \"" + tname + "\": invalid linkage \"" +
                                         linkage + "\" (allowed: static, shared)");
                        } else {
                            tgt.linkage = linkage;
                        }
                    }
                }

                // lang: the source-language override (the LANGUAGE CXX
                // equivalent). Built-in types only — a custom target never
                // compiles, so its lang is config passthrough (the
                // compile-channel exclusion, the asmFlags precedent).
                if (builtin_type && tv.contains("lang")) {
                    if (!tv["lang"].is_string()) {
                        diagnose(tv["lang"],
                                 "target field \"lang\" must be a string");
                    } else {
                        const std::string lang = tv["lang"].get<std::string>();
                        if (!detail::is_lang_value(lang)) {
                            diagnose(tv["lang"],
                                     "target \"" + tname + "\": invalid lang \"" +
                                         lang + "\" (allowed: c, cxx)");
                        } else {
                            tgt.lang = lang;
                        }
                    }
                }

                // Exports — the shared-lib ABI allowlist. Closed
                // shape: an array of non-empty linker identifiers
                // ([A-Za-z_][A-Za-z0-9_$]* — the is_linker_symbol_name
                // law). Duplicates are LEGAL here (the emitter sorts +
                // dedups — the determinism law); empty strings, non-
                // strings, non-arrays, and injection ("foo; local: *")
                // die HERE — the schema refuses to launder linker syntax
                // through a JSON string. Built-in types only (a plugin
                // target's exports are config passthrough).
                if (builtin_type && tv.contains("exports")) {
                    const auto& arr = tv["exports"];
                    if (!arr.is_array()) {
                        diagnose(arr,
                                 "target field \"exports\" must be an array"
                                 " of strings");
                    } else {
                        for (const auto& el : arr) {
                            if (!el.is_string()) {
                                diagnose(el,
                                         "target field \"exports\" elements"
                                         " must be strings");
                            } else {
                                const std::string s = el.get<std::string>();
                                if (!detail::is_linker_symbol_name(s)) {
                                    diagnose(el,
                                             "target field \"exports\" entries"
                                             " must match"
                                             " [A-Za-z_][A-Za-z0-9_$]*"
                                             " (got \"" +
                                                 s + "\")");
                                } else {
                                    tgt.exports.push_back(s);
                                }
                            }
                        }
                    }
                }

                // sharedVersion — the versioned shared lib's version
                // (X.Y.Z; the domain is pinned by is_shared_version).
                // Built-in types only; the type jurisdiction rides below
                // (app/test/custom die — the exports precedent).
                if (builtin_type && tv.contains("sharedVersion")) {
                    if (!tv["sharedVersion"].is_string()) {
                        diagnose(tv["sharedVersion"],
                                 "target field \"sharedVersion\" must be a"
                                 " string");
                    } else {
                        const std::string sv =
                            tv["sharedVersion"].get<std::string>();
                        if (!detail::is_shared_version(sv)) {
                            diagnose(tv["sharedVersion"],
                                     "target \"" + tname +
                                         "\": invalid sharedVersion \"" + sv +
                                         "\" (expected X.Y.Z — three dot-"
                                         "separated non-negative integers)");
                        } else {
                            tgt.shared_version = sv;
                        }
                    }
                }

                // soname — the ABI number override (digits only). Requires
                // sharedVersion: an orphan soname names nothing, and it
                // dies HERE, not in the emitter.
                if (builtin_type && tv.contains("soname")) {
                    if (!tv["soname"].is_string()) {
                        diagnose(tv["soname"],
                                 "target field \"soname\" must be a string");
                    } else {
                        const std::string sn = tv["soname"].get<std::string>();
                        if (!detail::is_soname_number(sn)) {
                            diagnose(tv["soname"],
                                     "target \"" + tname +
                                         "\": invalid soname \"" + sn +
                                         "\" (expected the ABI number —"
                                         " digits only)");
                        } else {
                            tgt.soname = sn;
                        }
                    }
                }
                if (builtin_type && !tgt.soname.empty() &&
                    tgt.shared_version.empty()) {
                    diagnose(tv, "target \"" + tname +
                                     "\": soname requires sharedVersion (the"
                                     " soname numbers the versioned ABI)");
                }

                // Pch — the PCH channel's header path (a string).
                // Built-in types only; a plugin target's pch is config
                // passthrough. The emitter owns the mechanism; the schema
                // owns the shape.
                if (builtin_type && tv.contains("pch")) {
                    if (!tv["pch"].is_string()) {
                        diagnose(tv["pch"],
                                 "target field \"pch\" must be a string");
                    } else {
                        tgt.pch = tv["pch"].get<std::string>();
                    }
                }

                // NasmFormat — the .asm channel's object format
                // override (a string; nasm's -f vocabulary). Built-in types
                // only. Empty = infer from the ACTIVE triple (the emitter's
                // fallback law).
                if (builtin_type && tv.contains("nasmFormat")) {
                    if (!tv["nasmFormat"].is_string()) {
                        diagnose(tv["nasmFormat"],
                                 "target field \"nasmFormat\" must be a"
                                 " string");
                    } else {
                        tgt.nasm_format = tv["nasmFormat"].get<std::string>();
                    }
                }

                // Unity — the batch size (a positive integer).
                // Built-in types only; 0 or negative dies naming the member
                // (a batch of nothing is a lie — the schema owns the domain).
                if (builtin_type && tv.contains("unity")) {
                    if (!tv["unity"].is_number_integer()) {
                        diagnose(tv["unity"],
                                 "target field \"unity\" must be an integer");
                    } else {
                        const long long batch = tv["unity"].get<long long>();
                        if (batch < 1) {
                            diagnose(tv["unity"],
                                     "target field \"unity\" must be >= 1 "
                                     "(a batch of nothing is a lie)");
                        } else {
                            tgt.unity = static_cast<int>(batch);
                        }
                    }
                }

                // Optimize — the target's OWN optimization level, the
                // global field's domain (0..3) per-target. Absent = -1 (inherit
                // the global channel). Built-in types only; the custom exclusion
                // rides below (a custom target has no compile edges for a level
                // to tune).
                if (builtin_type && tv.contains("optimize")) {
                    if (!tv["optimize"].is_number_integer()) {
                        diagnose(tv["optimize"],
                                 "target field \"optimize\" must be an integer");
                    } else {
                        const long long level = tv["optimize"].get<long long>();
                        if (level < 0 || level > 3) {
                            diagnose(tv["optimize"],
                                     "target field \"optimize\" must be in 0..3");
                        } else {
                            tgt.optimize = static_cast<int>(level);
                        }
                    }
                }

                // Type-appropriateness: cmd/inputs/outputs are custom channels;
                // the compile channels mean nothing on a custom target. Both
                // directions die at parse time — schema-driven, not a ninja
                // mystery. Built-in types only: a plugin target's fields are the
                // plugin's business, full stop.
                if (!builtin_type) {
                    // open config — nothing to judge.
                } else if (tgt.type == "custom") {
                    for (const char* compile_field :
                         {"src", "deps", "linkage", "pch", "unity", "modules",
                          "asmFlags", "nasmFormat", "includeDirs",
                          "publicIncludeDirs", "optimize", "exports",
                          "sharedVersion", "soname"}) {
                        if (tv.contains(compile_field)) {
                            diagnose(tv, "target field \"" +
                                              std::string(compile_field) +
                                              "\" has no meaning on a custom target"
                                              " (custom targets use cmd/inputs/outputs)");
                        }
                    }
                    if (!tv.contains("cmd") || tgt.cmd.empty()) {
                        diagnose(tv, "custom target \"" + tname +
                                          "\" must declare a non-empty \"cmd\"");
                    }
                    if (!tv.contains("outputs") || tgt.outputs.empty()) {
                        diagnose(tv, "custom target \"" + tname +
                                          "\" must declare a non-empty \"outputs\"");
                    }
                    // Outputs are CREATED, never searched: no glob magic there.
                    // Asymmetry is the semantics — inputs are searched, so globs
                    // live in inputs only.
                    for (const auto& o : tgt.outputs) {
                        if (o.find_first_of("*?[") != std::string::npos) {
                            diagnose(tv, "output \"" + o +
                                              "\" contains glob magic; outputs must"
                                              " be concrete paths");
                        }
                    }
                } else {
                    for (const char* custom_field : {"cmd", "inputs", "outputs"}) {
                        if (tv.contains(custom_field)) {
                            diagnose(tv, "field \"" + std::string(custom_field) +
                                              "\" is valid only on custom targets");
                        }
                    }
                    // THE EXPORTS JURISDICTION — app/test have no
                    // dynamic symbol table to steer: the member dies here
                    // naming the target and the field (the structural
                    // exclusion law — custom joined the list above; lib
                    // keeps the channel, static or shared: a library's
                    // public ABI belongs to the target definition).
                    if ((tgt.type == "app" || tgt.type == "test") &&
                        tv.contains("exports")) {
                        diagnose(tv, "target field \"exports\" has no meaning"
                                         " on a \"" +
                                         tgt.type +
                                         "\" target (exports steer a shared"
                                         " lib's dynamic symbol table)");
                    }
                    // THE SHARED-VERSION JURISDICTION — app/test have no
                    // SONAME to steer: the members die here (the exports
                    // jurisdiction law, extended).
                    for (const char* versioned_field :
                         {"sharedVersion", "soname"}) {
                        if ((tgt.type == "app" || tgt.type == "test") &&
                            tv.contains(versioned_field)) {
                            diagnose(tv, "target field \"" +
                                             std::string(versioned_field) +
                                             "\" has no meaning on a \"" +
                                             tgt.type +
                                             "\" target (it steers a"
                                             " versioned shared lib's"
                                             " SONAME + symlinks)");
                        }
                    }
                }

                vr.manifest.targets.push_back(std::move(tgt));
            }

            // Cross-target law: a dep must name an existing LIB target. An app
            // or test is not linkable; a ghost does not exist. Recover, report
            // every violation. Plugin targets are exempt: open config means the
            // plugin owns its deps channel (vcpm does not wire them).
            for (auto& tgt : vr.manifest.targets) {
                if (!detail::is_target_type(tgt.type)) continue;
                for (const auto& dep : tgt.deps) {
                    const auto found = std::find_if(
                        vr.manifest.targets.begin(), vr.manifest.targets.end(),
                        [&](const target& c) { return c.name == dep; });
                    if (found == vr.manifest.targets.end()) {
                        diagnose(t.find(tgt.name).value(),
                                 "target \"" + tgt.name + "\" deps on \"" + dep +
                                     "\", which is not a declared target");
                    } else if (found->type != "lib") {
                        diagnose(t.find(tgt.name).value(),
                                 "target \"" + tgt.name + "\" deps on \"" + dep +
                                     "\", which is type \"" + found->type +
                                     "\" (only lib targets can be deps)");
                    }
                }
            }

            // Cross-target law: every `after` entry must name a declared
            // target. Ghost names die like ghost deps — recover, report all.
            for (auto& tgt : vr.manifest.targets) {
                for (const auto& a : tgt.after) {
                    const auto found = std::find_if(
                        vr.manifest.targets.begin(), vr.manifest.targets.end(),
                        [&](const target& c) { return c.name == a; });
                    if (found == vr.manifest.targets.end()) {
                        diagnose(t.find(tgt.name).value(),
                                 "target \"" + tgt.name + "\" orders after \"" + a +
                                     "\", which is not a declared target");
                    }
                }
            }
        }
    }

    // THE REFERENCE LAW — a dep value "sdk" must find its SDK
    // DECLARED. This sweep runs after the targets walk, so target-level
    // object deps (folded into the global map at parse) are seen too:
    // declaration order in the document is irrelevant — the registry law's
    // own posture. (When-block deps fold at BUILD time, past this sweep;
    // resolve_sdk_deps guards them honestly at resolution — the
    // selectivity law gets its own failing test.)
    for (const auto& [dname, dspec] : vr.manifest.deps) {
        if (dspec.source_kind != "sdk") continue;
        if (vr.manifest.sdks.count(dname)) continue;
        std::string known;
        for (const auto& [sname, sspec] : vr.manifest.sdks) {
            if (!known.empty()) known += ", ";
            known += sname;
        }
        diagnose(v, "dep \"" + dname +
                        "\": value \"sdk\" references SDK \"" + dname +
                        "\", which is not declared in \"sdks\" (declared sdks: " +
                        (known.empty() ? "<none>" : known) + ")");
    }

    // The install block — optional, closed shape {targets, assets}.
    // Parsed AFTER targets regardless of document order: the listing check
    // needs the full target set (same precedent as the plugins binding).
    // Every listed name must be a declared app|lib target — tests don't ship,
    // ghosts don't exist, custom outputs ride the assets channel instead.
    if (v.contains("install")) {
        const auto& iv = v["install"];
        vr.manifest.has_install = true;
        if (!iv.is_object()) {
            diagnose(iv, "field \"install\" must be an object");
        } else {
            for (auto fit = iv.begin(); fit != iv.end(); ++fit) {
                const std::string key = fit.key();
                if (key != "targets" && key != "assets") {
                    diagnose(fit.value(),
                             "unknown field \"" + key +
                                 "\" in \"install\" (install fields: targets, assets)");
                }
            }
            if (iv.contains("targets")) {
                const auto& t = iv["targets"];
                if (!t.is_array()) {
                    diagnose(t, "field \"install.targets\" must be an array of strings");
                } else {
                    for (const auto& el : t) {
                        if (!el.is_string()) {
                            diagnose(el, "field \"install.targets\" entries must be strings");
                            continue;
                        }
                        const std::string name = el.get<std::string>();
                        const auto found = std::find_if(
                            vr.manifest.targets.begin(),
                            vr.manifest.targets.end(),
                            [&](const target& c) { return c.name == name; });
                        if (found == vr.manifest.targets.end()) {
                            diagnose(el, "install lists \"" + name +
                                             "\", which is not a declared target");
                        } else if (found->type != "app" && found->type != "lib") {
                            diagnose(el, "install lists \"" + name +
                                             "\", which is type \"" + found->type +
                                             "\" (only app and lib targets ship)");
                        } else {
                            vr.manifest.install_targets.push_back(name);
                        }
                    }
                }
            }
            if (iv.contains("assets")) {
                const auto& a = iv["assets"];
                if (!a.is_array()) {
                    diagnose(a, "field \"install.assets\" must be an array of {from, to} objects");
                } else {
                    for (const auto& el : a) {
                        if (!el.is_object()) {
                            diagnose(el, "install.assets entries must be objects with \"from\" and \"to\"");
                            continue;
                        }
                        install_asset asset;
                        bool entry_ok = true;
                        for (auto fit = el.begin(); fit != el.end(); ++fit) {
                            const std::string key = fit.key();
                            if (key != "from" && key != "to") {
                                diagnose(fit.value(),
                                         "unknown field \"" + key +
                                             "\" in install.assets entry (fields: from, to)");
                                entry_ok = false;
                            } else if (!fit.value().is_string() ||
                                       fit.value().get<std::string>().empty()) {
                                diagnose(fit.value(), "install.assets field \"" +
                                         key + "\" must be a non-empty string");
                                entry_ok = false;
                            } else if (key == "from") {
                                asset.from = fit.value().get<std::string>();
                            } else {
                                asset.to = fit.value().get<std::string>();
                            }
                        }
                        if (entry_ok && (asset.from.empty() || asset.to.empty())) {
                            diagnose(el, "install.assets entries require both \"from\" and \"to\"");
                            entry_ok = false;
                        }
                        if (entry_ok)
                            vr.manifest.install_assets.push_back(std::move(asset));
                    }
                }
            }
        }
    }

    vr.ok = vr.errors.empty();
    return vr;
}

} // namespace vcpm::manifest