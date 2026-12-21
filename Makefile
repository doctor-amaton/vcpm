# vcpm bootstrap build — hand-written, dependency-free by design.
#
# Out-of-source: every artifact lands in build/ (gitignored). Sacred law:
# `clean` touches ONLY build/. Never the source tree, never .git.
#
# The one vendored dependency (nlohmann/json, MIT) is compiled with
# -DJSON_DIAGNOSTIC_POSITIONS=1: that enables public start_pos()/end_pos()
# on parsed values — the position oracle behind file:line:col diagnostics.
# src/vcpm/json.hpp #errors if the define is missing. Compiler-enforced,
# not honor-enforced.

CXX ?= g++
CXXFLAGS := -std=c++20 -Wall -Wextra -DJSON_DIAGNOSTIC_POSITIONS=1 -Isrc -Ithird_party
BUILD := build

HEADERS := src/vcpm/json.hpp src/vcpm/glob.hpp src/vcpm/lockfile.hpp src/vcpm/compdb.hpp src/vcpm/sha256.hpp src/vcpm/sha1.hpp src/vcpm/export_ir.hpp src/vcpm/export.hpp src/vcpm/template.hpp src/vcpm/dep_graph.hpp src/vcpm/licenses.hpp src/vcpm/sbom.hpp src/vcpm/manifest.hpp src/vcpm/ninja.hpp src/vcpm/hostdeps.hpp src/vcpm/install.hpp src/vcpm/build.hpp src/vcpm/package.hpp src/vcpm/init.hpp src/vcpm/run.hpp src/vcpm/test.hpp src/vcpm/doctor.hpp src/vcpm/usage.hpp src/vcpm/config_cli.hpp src/vcpm/compdb_cli.hpp src/vcpm/validate.hpp src/vcpm/config.hpp src/vcpm/channel_policy.hpp src/vcpm/prebuilt.hpp src/vcpm/plugins.hpp src/vcpm/caps_cache.hpp src/vcpm/cli_state.hpp src/vcpm/cli_util.hpp src/vcpm/resolution.hpp src/vcpm/license_gate.hpp src/vcpm/sbom_cli.hpp src/vcpm/mutators.hpp src/vcpm/toolchains.hpp third_party/nlohmann/json.hpp tests/harness.hpp

.PHONY: all check clean install uninstall examples

PREFIX ?= /usr/local

all: $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl $(BUILD)/test_manifest $(BUILD)/test_ninja $(BUILD)/test_install $(BUILD)/test_custom $(BUILD)/test_dogfood $(BUILD)/test_sysdeps $(BUILD)/test_globs $(BUILD)/test_plugins $(BUILD)/test_glsl_plugin $(BUILD)/test_plugin_sysdeps $(BUILD)/test_selfhost $(BUILD)/test_dist $(BUILD)/test_lockfile $(BUILD)/test_compdb $(BUILD)/test_prefix_install $(BUILD)/test_uninstall $(BUILD)/test_registries $(BUILD)/test_path_deps $(BUILD)/test_git_deps $(BUILD)/test_cross $(BUILD)/test_library_interop $(BUILD)/test_distro_packaging $(BUILD)/test_modern_cpp $(BUILD)/test_adoption $(BUILD)/test_assembly $(BUILD)/test_export $(BUILD)/test_transitive_graph $(BUILD)/test_when_fold $(BUILD)/test_topological $(BUILD)/test_lockfile_v2 $(BUILD)/test_env $(BUILD)/test_cchannel $(BUILD)/test_optchannel $(BUILD)/test_exports $(BUILD)/test_sbom_and_add $(BUILD)/test_evidence $(BUILD)/test_sbom $(BUILD)/test_config $(BUILD)/test_cli $(BUILD)/test_prebuilt $(BUILD)/test_favorite_color $(BUILD)/test_structure $(BUILD)/test_soname $(BUILD)/test_system_first $(BUILD)/test_channel_policy $(BUILD)/test_appimage

# The CLI is several translation units: main.cpp (the dispatch shell)
# links with the organs (cli_util, resolution, install, build, export,
# package, init, run, test, doctor, usage, config_cli, compdb_cli,
# validate, license_gate, sbom_cli, mutators). Each .cpp compiles to an
# object; the link is one command.
# HEADERS is the coarse dependency — a header change rebuilds every object
# (the bootstrap build stays dependency-free by design).
CLI_OBJS := $(BUILD)/main.o $(BUILD)/cli_util.o $(BUILD)/resolution.o \
            $(BUILD)/install.o $(BUILD)/build.o $(BUILD)/export.o \
            $(BUILD)/package.o $(BUILD)/init.o $(BUILD)/run.o \
            $(BUILD)/test.o $(BUILD)/doctor.o $(BUILD)/usage.o \
            $(BUILD)/config_cli.o $(BUILD)/compdb_cli.o \
            $(BUILD)/validate.o $(BUILD)/license_gate.o \
            $(BUILD)/sbom_cli.o $(BUILD)/mutators.o

$(BUILD)/%.o: src/vcpm/%.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/vcpm: $(CLI_OBJS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $(CLI_OBJS)

# The bundled GLSL plugin: first-party C++, same flags, vendored nlohmann.
# It is a normal program speaking the plugin wire protocol — product knowledge
# about GLSL lives HERE, never in the schema.
$(BUILD)/vcpm-plugin-glsl: src/plugins/glsl_main.cpp third_party/nlohmann/json.hpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ src/plugins/glsl_main.cpp

$(BUILD)/test_manifest: tests/test_manifest.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_manifest.cpp

$(BUILD)/test_ninja: tests/test_ninja.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_ninja.cpp

$(BUILD)/test_install: tests/test_install.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_install.cpp

$(BUILD)/test_custom: tests/test_custom.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_custom.cpp

$(BUILD)/test_dogfood: tests/test_dogfood.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_dogfood.cpp

$(BUILD)/test_sysdeps: tests/test_sysdeps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_sysdeps.cpp

$(BUILD)/test_globs: tests/test_globs.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_globs.cpp

$(BUILD)/test_plugins: tests/test_plugins.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_plugins.cpp

$(BUILD)/test_glsl_plugin: tests/test_glsl_plugin.cpp $(HEADERS) $(BUILD)/vcpm-plugin-glsl | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_glsl_plugin.cpp

$(BUILD)/test_plugin_sysdeps: tests/test_plugin_sysdeps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_plugin_sysdeps.cpp

$(BUILD)/test_selfhost: tests/test_selfhost.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_selfhost.cpp

$(BUILD)/test_dist: tests/test_dist.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_dist.cpp

$(BUILD)/test_lockfile: tests/test_lockfile.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_lockfile.cpp

$(BUILD)/test_compdb: tests/test_compdb.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_compdb.cpp

$(BUILD)/test_prefix_install: tests/test_prefix_install.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_prefix_install.cpp

$(BUILD)/test_uninstall: tests/test_uninstall.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_uninstall.cpp

$(BUILD)/test_registries: tests/test_registries.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_registries.cpp

$(BUILD)/test_path_deps: tests/test_path_deps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_path_deps.cpp

$(BUILD)/test_git_deps: tests/test_git_deps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_git_deps.cpp

$(BUILD)/test_cross: tests/test_cross.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_cross.cpp

$(BUILD)/test_library_interop: tests/test_library_interop.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_library_interop.cpp

$(BUILD)/test_distro_packaging: tests/test_distro_packaging.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_distro_packaging.cpp

$(BUILD)/test_modern_cpp: tests/test_modern_cpp.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_modern_cpp.cpp

$(BUILD)/test_adoption: tests/test_adoption.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_adoption.cpp

$(BUILD)/test_assembly: tests/test_assembly.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_assembly.cpp

$(BUILD)/test_export: tests/test_export.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_export.cpp

$(BUILD)/test_transitive_graph: tests/test_transitive_graph.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_transitive_graph.cpp

$(BUILD)/test_when_fold: tests/test_when_fold.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_when_fold.cpp

$(BUILD)/test_topological: tests/test_topological.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_topological.cpp

$(BUILD)/test_lockfile_v2: tests/test_lockfile_v2.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_lockfile_v2.cpp

$(BUILD)/test_env: tests/test_env.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_env.cpp

$(BUILD)/test_cchannel: tests/test_cchannel.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_cchannel.cpp

$(BUILD)/test_optchannel: tests/test_optchannel.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_optchannel.cpp

$(BUILD)/test_exports: tests/test_exports.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_exports.cpp

$(BUILD)/test_sbom_and_add: tests/test_sbom_and_add.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_sbom_and_add.cpp

$(BUILD)/test_evidence: tests/test_evidence.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_evidence.cpp

$(BUILD)/test_sbom: tests/test_sbom.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_sbom.cpp

$(BUILD)/test_config: tests/test_config.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_config.cpp

$(BUILD)/test_cli: tests/test_cli.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_cli.cpp

$(BUILD)/test_prebuilt: tests/test_prebuilt.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_prebuilt.cpp

$(BUILD)/test_favorite_color: tests/test_favorite_color.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_favorite_color.cpp

$(BUILD)/test_structure: tests/test_structure.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_structure.cpp

$(BUILD)/test_soname: tests/test_soname.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_soname.cpp

$(BUILD)/test_system_first: tests/test_system_first.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_system_first.cpp

$(BUILD)/test_channel_policy: tests/test_channel_policy.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_channel_policy.cpp

$(BUILD)/test_appimage: tests/test_appimage.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_appimage.cpp

$(BUILD):
	mkdir -p $(BUILD)

check: $(BUILD)/test_manifest $(BUILD)/test_ninja $(BUILD)/test_install $(BUILD)/test_custom $(BUILD)/test_dogfood $(BUILD)/test_sysdeps $(BUILD)/test_globs $(BUILD)/test_plugins $(BUILD)/test_glsl_plugin $(BUILD)/test_plugin_sysdeps $(BUILD)/test_selfhost $(BUILD)/test_dist $(BUILD)/test_lockfile $(BUILD)/test_compdb $(BUILD)/test_prefix_install $(BUILD)/test_uninstall $(BUILD)/test_registries $(BUILD)/test_path_deps $(BUILD)/test_git_deps $(BUILD)/test_cross $(BUILD)/test_library_interop $(BUILD)/test_distro_packaging $(BUILD)/test_modern_cpp $(BUILD)/test_adoption $(BUILD)/test_assembly $(BUILD)/test_export $(BUILD)/test_transitive_graph $(BUILD)/test_when_fold $(BUILD)/test_topological $(BUILD)/test_lockfile_v2 $(BUILD)/test_env $(BUILD)/test_cchannel $(BUILD)/test_optchannel $(BUILD)/test_exports $(BUILD)/test_sbom_and_add $(BUILD)/test_evidence $(BUILD)/test_sbom $(BUILD)/test_config $(BUILD)/test_cli $(BUILD)/test_prebuilt $(BUILD)/test_favorite_color $(BUILD)/test_structure $(BUILD)/test_soname $(BUILD)/test_system_first $(BUILD)/test_channel_policy $(BUILD)/test_appimage $(BUILD)/vcpm
	./$(BUILD)/test_manifest ./$(BUILD)/vcpm
	./$(BUILD)/test_ninja ./$(BUILD)/vcpm
	./$(BUILD)/test_install ./$(BUILD)/vcpm
	./$(BUILD)/test_custom ./$(BUILD)/vcpm
	./$(BUILD)/test_dogfood ./$(BUILD)/vcpm
	./$(BUILD)/test_sysdeps ./$(BUILD)/vcpm
	./$(BUILD)/test_globs ./$(BUILD)/vcpm
	./$(BUILD)/test_plugins ./$(BUILD)/vcpm
	./$(BUILD)/test_glsl_plugin ./$(BUILD)/vcpm
	./$(BUILD)/test_plugin_sysdeps ./$(BUILD)/vcpm
	./$(BUILD)/test_selfhost ./$(BUILD)/vcpm
	./$(BUILD)/test_dist ./$(BUILD)/vcpm
	./$(BUILD)/test_lockfile ./$(BUILD)/vcpm
	./$(BUILD)/test_compdb ./$(BUILD)/vcpm
	./$(BUILD)/test_prefix_install ./$(BUILD)/vcpm
	./$(BUILD)/test_uninstall ./$(BUILD)/vcpm
	./$(BUILD)/test_registries ./$(BUILD)/vcpm
	./$(BUILD)/test_path_deps ./$(BUILD)/vcpm
	./$(BUILD)/test_git_deps ./$(BUILD)/vcpm
	./$(BUILD)/test_cross ./$(BUILD)/vcpm
	./$(BUILD)/test_library_interop ./$(BUILD)/vcpm
	./$(BUILD)/test_distro_packaging ./$(BUILD)/vcpm
	./$(BUILD)/test_modern_cpp ./$(BUILD)/vcpm
	./$(BUILD)/test_adoption ./$(BUILD)/vcpm
	./$(BUILD)/test_assembly ./$(BUILD)/vcpm
	./$(BUILD)/test_export ./$(BUILD)/vcpm
	./$(BUILD)/test_transitive_graph ./$(BUILD)/vcpm
	./$(BUILD)/test_when_fold ./$(BUILD)/vcpm
	./$(BUILD)/test_topological ./$(BUILD)/vcpm
	./$(BUILD)/test_lockfile_v2 ./$(BUILD)/vcpm
	./$(BUILD)/test_env ./$(BUILD)/vcpm
	./$(BUILD)/test_cchannel ./$(BUILD)/vcpm
	./$(BUILD)/test_optchannel ./$(BUILD)/vcpm
	./$(BUILD)/test_exports ./$(BUILD)/vcpm
	./$(BUILD)/test_sbom_and_add ./$(BUILD)/vcpm
	./$(BUILD)/test_evidence ./$(BUILD)/vcpm
	./$(BUILD)/test_sbom ./$(BUILD)/vcpm
	./$(BUILD)/test_config ./$(BUILD)/vcpm
	./$(BUILD)/test_cli ./$(BUILD)/vcpm
	./$(BUILD)/test_prebuilt ./$(BUILD)/vcpm
	./$(BUILD)/test_favorite_color ./$(BUILD)/vcpm
	./$(BUILD)/test_structure ./$(BUILD)/vcpm
	./$(BUILD)/test_soname ./$(BUILD)/vcpm
	./$(BUILD)/test_system_first ./$(BUILD)/vcpm
	./$(BUILD)/test_channel_policy ./$(BUILD)/vcpm
	./$(BUILD)/test_appimage ./$(BUILD)/vcpm

# The examples suite: every documented example, built by the real vcpm
# binary, with its observable result asserted. Skips are honest — a case
# the machine cannot prove reports why, instead of passing silently.
examples: $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl
	./examples/run.sh ./$(BUILD)/vcpm ./$(BUILD)/vcpm-plugin-glsl

# Single-binary install — the npm `install -g` moment. The product
# pair (vcpm + vcpm-plugin-glsl) lands in $(PREFIX)/bin; nothing else, ever.
# The sacred law extends here: install/uninstall touch ONLY $(PREFIX)/bin
# and $(PREFIX)/share/man — never the source tree, never .git.
install: $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl
	mkdir -p $(PREFIX)/bin
	install -m 755 $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl $(PREFIX)/bin/
	mkdir -p $(PREFIX)/share/man/man1 $(PREFIX)/share/man/man5
	install -m 644 man/vcpm.1 $(PREFIX)/share/man/man1/
	install -m 644 man/vcpm.json.5 $(PREFIX)/share/man/man5/

uninstall:
	rm -f $(PREFIX)/bin/vcpm $(PREFIX)/bin/vcpm-plugin-glsl
	rm -f $(PREFIX)/share/man/man1/vcpm.1 $(PREFIX)/share/man/man5/vcpm.json.5

clean:
	rm -rf $(BUILD)