# vcpm bootstrap build — hand-written, dependency-free by design (V1).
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

HEADERS := src/vcpm/json.hpp src/vcpm/glob.hpp src/vcpm/lockfile.hpp src/vcpm/compdb.hpp src/vcpm/sha256.hpp src/vcpm/sha1.hpp src/vcpm/export_ir.hpp src/vcpm/template.hpp src/vcpm/dep_graph.hpp src/vcpm/licenses.hpp src/vcpm/sbom.hpp src/vcpm/manifest.hpp src/vcpm/ninja.hpp src/vcpm/hostdeps.hpp src/vcpm/plugins.hpp src/vcpm/caps_cache.hpp src/vcpm/cli_state.hpp src/vcpm/cli_util.hpp src/vcpm/resolution.hpp src/vcpm/license_gate.hpp src/vcpm/sbom_cli.hpp src/vcpm/mutators.hpp src/vcpm/toolchains.hpp third_party/nlohmann/json.hpp tests/harness.hpp

.PHONY: all check clean install uninstall

PREFIX ?= /usr/local

all: $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl $(BUILD)/test_v1_manifest $(BUILD)/test_v2_ninja $(BUILD)/test_v3_install $(BUILD)/test_v4_custom $(BUILD)/test_v5_dogfood $(BUILD)/test_v6_sysdeps $(BUILD)/test_v7_test_globs $(BUILD)/test_v8_plugins $(BUILD)/test_v8_glsl_plugin $(BUILD)/test_v8_sysdeps $(BUILD)/test_v9_selfhost $(BUILD)/test_v10_dist $(BUILD)/test_v10_lockfile $(BUILD)/test_v11_compdb $(BUILD)/test_v12_prefix_install $(BUILD)/test_v12_uninstall $(BUILD)/test_v13_registries $(BUILD)/test_v13_path_deps $(BUILD)/test_v13_git_deps $(BUILD)/test_v14_cross $(BUILD)/test_v15_library_interop $(BUILD)/test_v16_distro_packaging $(BUILD)/test_v17_modern_cpp $(BUILD)/test_v18_adoption $(BUILD)/test_v19_assembly $(BUILD)/test_v20_export $(BUILD)/test_v21_transitive_graph $(BUILD)/test_v21_when_fold $(BUILD)/test_v21_topological $(BUILD)/test_v21_lockfile_v2 $(BUILD)/test_v22_env $(BUILD)/test_v22_cchannel $(BUILD)/test_v22_optchannel $(BUILD)/test_v22_exports $(BUILD)/test_v23_sbom_and_add $(BUILD)/test_v23_evidence $(BUILD)/test_v23_sbom $(BUILD)/test_v24_config $(BUILD)/test_v24_cli $(BUILD)/test_v25_prebuilt $(BUILD)/test_favorite_color $(BUILD)/test_structure

# The CLI is several translation units: main.cpp (dispatch + the organs not
# yet extracted) links with the extracted organs (cli_util, license_gate,
# sbom_cli). Each .cpp compiles to an object; the link is one command.
# HEADERS is the coarse dependency — a header change rebuilds every object
# (the bootstrap build stays dependency-free by design).
CLI_OBJS := $(BUILD)/main.o $(BUILD)/cli_util.o $(BUILD)/resolution.o \
            $(BUILD)/license_gate.o $(BUILD)/sbom_cli.o $(BUILD)/mutators.o

$(BUILD)/%.o: src/vcpm/%.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/vcpm: $(CLI_OBJS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $(CLI_OBJS)

# The bundled GLSL plugin: first-party C++, same flags, vendored nlohmann.
# It is a normal program speaking the V8 wire protocol — product knowledge
# about GLSL lives HERE, never in the schema.
$(BUILD)/vcpm-plugin-glsl: src/plugins/glsl_main.cpp third_party/nlohmann/json.hpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ src/plugins/glsl_main.cpp

$(BUILD)/test_v1_manifest: tests/test_v1_manifest.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v1_manifest.cpp

$(BUILD)/test_v2_ninja: tests/test_v2_ninja.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v2_ninja.cpp

$(BUILD)/test_v3_install: tests/test_v3_install.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v3_install.cpp

$(BUILD)/test_v4_custom: tests/test_v4_custom.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v4_custom.cpp

$(BUILD)/test_v5_dogfood: tests/test_v5_dogfood.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v5_dogfood.cpp

$(BUILD)/test_v6_sysdeps: tests/test_v6_sysdeps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v6_sysdeps.cpp

$(BUILD)/test_v7_test_globs: tests/test_v7_test_globs.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v7_test_globs.cpp

$(BUILD)/test_v8_plugins: tests/test_v8_plugins.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v8_plugins.cpp

$(BUILD)/test_v8_glsl_plugin: tests/test_v8_glsl_plugin.cpp $(HEADERS) $(BUILD)/vcpm-plugin-glsl | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v8_glsl_plugin.cpp

$(BUILD)/test_v8_sysdeps: tests/test_v8_sysdeps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v8_sysdeps.cpp

$(BUILD)/test_v9_selfhost: tests/test_v9_selfhost.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v9_selfhost.cpp

$(BUILD)/test_v10_dist: tests/test_v10_dist.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v10_dist.cpp

$(BUILD)/test_v10_lockfile: tests/test_v10_lockfile.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v10_lockfile.cpp

$(BUILD)/test_v11_compdb: tests/test_v11_compdb.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v11_compdb.cpp

$(BUILD)/test_v12_prefix_install: tests/test_v12_prefix_install.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v12_prefix_install.cpp

$(BUILD)/test_v12_uninstall: tests/test_v12_uninstall.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v12_uninstall.cpp

$(BUILD)/test_v13_registries: tests/test_v13_registries.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v13_registries.cpp

$(BUILD)/test_v13_path_deps: tests/test_v13_path_deps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v13_path_deps.cpp

$(BUILD)/test_v13_git_deps: tests/test_v13_git_deps.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v13_git_deps.cpp

$(BUILD)/test_v14_cross: tests/test_v14_cross.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v14_cross.cpp

$(BUILD)/test_v15_library_interop: tests/test_v15_library_interop.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v15_library_interop.cpp

$(BUILD)/test_v16_distro_packaging: tests/test_v16_distro_packaging.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v16_distro_packaging.cpp

$(BUILD)/test_v17_modern_cpp: tests/test_v17_modern_cpp.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v17_modern_cpp.cpp

$(BUILD)/test_v18_adoption: tests/test_v18_adoption.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v18_adoption.cpp

$(BUILD)/test_v19_assembly: tests/test_v19_assembly.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v19_assembly.cpp

$(BUILD)/test_v20_export: tests/test_v20_export.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v20_export.cpp

$(BUILD)/test_v21_transitive_graph: tests/test_v21_transitive_graph.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v21_transitive_graph.cpp

$(BUILD)/test_v21_when_fold: tests/test_v21_when_fold.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v21_when_fold.cpp

$(BUILD)/test_v21_topological: tests/test_v21_topological.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v21_topological.cpp

$(BUILD)/test_v21_lockfile_v2: tests/test_v21_lockfile_v2.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v21_lockfile_v2.cpp

$(BUILD)/test_v22_env: tests/test_v22_env.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v22_env.cpp

$(BUILD)/test_v22_cchannel: tests/test_v22_cchannel.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v22_cchannel.cpp

$(BUILD)/test_v22_optchannel: tests/test_v22_optchannel.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v22_optchannel.cpp

$(BUILD)/test_v22_exports: tests/test_v22_exports.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v22_exports.cpp

$(BUILD)/test_v23_sbom_and_add: tests/test_v23_sbom_and_add.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v23_sbom_and_add.cpp

$(BUILD)/test_v23_evidence: tests/test_v23_evidence.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v23_evidence.cpp

$(BUILD)/test_v23_sbom: tests/test_v23_sbom.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v23_sbom.cpp

$(BUILD)/test_v24_config: tests/test_v24_config.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v24_config.cpp

$(BUILD)/test_v24_cli: tests/test_v24_cli.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v24_cli.cpp

$(BUILD)/test_v25_prebuilt: tests/test_v25_prebuilt.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_v25_prebuilt.cpp

$(BUILD)/test_favorite_color: tests/test_favorite_color.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_favorite_color.cpp

$(BUILD)/test_structure: tests/test_structure.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/test_structure.cpp

$(BUILD):
	mkdir -p $(BUILD)

check: $(BUILD)/test_v1_manifest $(BUILD)/test_v2_ninja $(BUILD)/test_v3_install $(BUILD)/test_v4_custom $(BUILD)/test_v5_dogfood $(BUILD)/test_v6_sysdeps $(BUILD)/test_v7_test_globs $(BUILD)/test_v8_plugins $(BUILD)/test_v8_glsl_plugin $(BUILD)/test_v8_sysdeps $(BUILD)/test_v9_selfhost $(BUILD)/test_v10_dist $(BUILD)/test_v10_lockfile $(BUILD)/test_v11_compdb $(BUILD)/test_v12_prefix_install $(BUILD)/test_v12_uninstall $(BUILD)/test_v13_registries $(BUILD)/test_v13_path_deps $(BUILD)/test_v13_git_deps $(BUILD)/test_v14_cross $(BUILD)/test_v15_library_interop $(BUILD)/test_v16_distro_packaging $(BUILD)/test_v17_modern_cpp $(BUILD)/test_v18_adoption $(BUILD)/test_v19_assembly $(BUILD)/test_v20_export $(BUILD)/test_v21_transitive_graph $(BUILD)/test_v21_when_fold $(BUILD)/test_v21_topological $(BUILD)/test_v21_lockfile_v2 $(BUILD)/test_v22_env $(BUILD)/test_v22_cchannel $(BUILD)/test_v22_optchannel $(BUILD)/test_v22_exports $(BUILD)/test_v23_sbom_and_add $(BUILD)/test_v23_evidence $(BUILD)/test_v23_sbom $(BUILD)/test_v24_config $(BUILD)/test_v24_cli $(BUILD)/test_v25_prebuilt $(BUILD)/test_favorite_color $(BUILD)/test_structure $(BUILD)/vcpm
	./$(BUILD)/test_v1_manifest ./$(BUILD)/vcpm
	./$(BUILD)/test_v2_ninja ./$(BUILD)/vcpm
	./$(BUILD)/test_v3_install ./$(BUILD)/vcpm
	./$(BUILD)/test_v4_custom ./$(BUILD)/vcpm
	./$(BUILD)/test_v5_dogfood ./$(BUILD)/vcpm
	./$(BUILD)/test_v6_sysdeps ./$(BUILD)/vcpm
	./$(BUILD)/test_v7_test_globs ./$(BUILD)/vcpm
	./$(BUILD)/test_v8_plugins ./$(BUILD)/vcpm
	./$(BUILD)/test_v8_glsl_plugin ./$(BUILD)/vcpm
	./$(BUILD)/test_v8_sysdeps ./$(BUILD)/vcpm
	./$(BUILD)/test_v9_selfhost ./$(BUILD)/vcpm
	./$(BUILD)/test_v10_dist ./$(BUILD)/vcpm
	./$(BUILD)/test_v10_lockfile ./$(BUILD)/vcpm
	./$(BUILD)/test_v11_compdb ./$(BUILD)/vcpm
	./$(BUILD)/test_v12_prefix_install ./$(BUILD)/vcpm
	./$(BUILD)/test_v12_uninstall ./$(BUILD)/vcpm
	./$(BUILD)/test_v13_registries ./$(BUILD)/vcpm
	./$(BUILD)/test_v13_path_deps ./$(BUILD)/vcpm
	./$(BUILD)/test_v13_git_deps ./$(BUILD)/vcpm
	./$(BUILD)/test_v14_cross ./$(BUILD)/vcpm
	./$(BUILD)/test_v15_library_interop ./$(BUILD)/vcpm
	./$(BUILD)/test_v16_distro_packaging ./$(BUILD)/vcpm
	./$(BUILD)/test_v17_modern_cpp ./$(BUILD)/vcpm
	./$(BUILD)/test_v18_adoption ./$(BUILD)/vcpm
	./$(BUILD)/test_v19_assembly ./$(BUILD)/vcpm
	./$(BUILD)/test_v20_export ./$(BUILD)/vcpm
	./$(BUILD)/test_v21_transitive_graph ./$(BUILD)/vcpm
	./$(BUILD)/test_v21_when_fold ./$(BUILD)/vcpm
	./$(BUILD)/test_v21_topological ./$(BUILD)/vcpm
	./$(BUILD)/test_v21_lockfile_v2 ./$(BUILD)/vcpm
	./$(BUILD)/test_v22_env ./$(BUILD)/vcpm
	./$(BUILD)/test_v22_cchannel ./$(BUILD)/vcpm
	./$(BUILD)/test_v22_optchannel ./$(BUILD)/vcpm
	./$(BUILD)/test_v22_exports ./$(BUILD)/vcpm
	./$(BUILD)/test_v23_sbom_and_add ./$(BUILD)/vcpm
	./$(BUILD)/test_v23_evidence ./$(BUILD)/vcpm
	./$(BUILD)/test_v23_sbom ./$(BUILD)/vcpm
	./$(BUILD)/test_v24_config ./$(BUILD)/vcpm
	./$(BUILD)/test_v24_cli ./$(BUILD)/vcpm
	./$(BUILD)/test_v25_prebuilt ./$(BUILD)/vcpm
	./$(BUILD)/test_favorite_color ./$(BUILD)/vcpm
	./$(BUILD)/test_structure ./$(BUILD)/vcpm

# V10-R1: single-binary install — the npm `install -g` moment. The product
# pair (vcpm + vcpm-plugin-glsl) lands in $(PREFIX)/bin; nothing else, ever.
# The sacred law extends here: install/uninstall touch ONLY $(PREFIX)/bin —
# never the source tree, never .git.
install: $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl
	mkdir -p $(PREFIX)/bin
	install -m 755 $(BUILD)/vcpm $(BUILD)/vcpm-plugin-glsl $(PREFIX)/bin/

uninstall:
	rm -f $(PREFIX)/bin/vcpm $(PREFIX)/bin/vcpm-plugin-glsl

clean:
	rm -rf $(BUILD)