// src/vcpm/plugins.hpp — V8: extendable build plugins, JSON over stdio.
//
// A plugin is an EXECUTABLE (bare name → vcpm-plugin-<name> on PATH; path
// entry → a repo-relative executable whose derived name is the basename minus
// the "vcpm-plugin-" prefix). vcpm invokes it once per plugin-type target per
// generation, hands it a payload on stdin, reads a closed-schema response on
// stdout, and lowers the result into build.ninja. The schema holds ZERO product
// knowledge: a plugin target's config is OPEN passthrough (the raw target
// object rides as "config"); the PROTOCOL is closed (unknown response fields
// die with precise diagnostics — the total-parser law, extended to the wire).
//
// The protocol (api_version 1):
//
//   stdin  →  { api_version: 1, project_root, build_dir, target_name,
//                config, context: { os, arch, triplet, optimize_level,
//                depsIncludeDirs, depsLibDirs, env } }
//   stdout ←  { api_version: 1, rules: [{name, command, description?}],
//                edges: [{outputs, rule, inputs?, vars?}],
//                exported_outputs, required_tools?, system_dependencies? }
//
// Laws enforced here:
//   - invocation is fork+execvp with SEPARATE stdout/stderr capture pipes and
//     waitpid (popen cannot isolate stderr for honest diagnostics);
//   - rule names live in a namespace shared with vcpm's built-ins (cxx/ar/
//     link/solink/custom_*): charset [A-Za-z0-9_-]+, no shadowing;
//   - strings crossing the wire carry no CR/LF (a newline in a rule command
//     would silently re-shape build.ninja — that is the mystery class we kill);
//   - plugin system_dependencies obey the V6 knowledge table: an unknown
//     capability dies naming the offender.

#pragma once

#include "vcpm/manifest.hpp"
#include "vcpm/hostdeps.hpp"

#include <nlohmann/json.hpp>

#include <poll.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace vcpm::plugins {

constexpr int api_version = 1;

} // namespace vcpm::plugins

extern char** environ; // POSIX: the process environment (global scope, as mandated)

namespace vcpm::plugins {

// ---------------------------------------------------------------------------
// plan shapes (what a validated response becomes)
// ---------------------------------------------------------------------------

struct plugin_rule {
    std::string name;
    std::string command;
    std::string description; // optional; empty when absent
    std::string plugin;      // provenance: which plugin declared it
    std::string target;      // provenance: first target served by it
};

struct plugin_edge {
    std::vector<std::string> outputs; // concrete, non-empty
    std::string rule;                 // references a rule in the SAME response
    std::vector<std::string> inputs;  // may be empty
    std::map<std::string, std::string> vars; // rendered per-edge, sorted
};

struct plugin_plan {
    std::string plugin_name; // the binding name (= the target type)
    std::string target_name;
    std::string executable; // resolved, absolute
    std::vector<plugin_rule> rules;
    std::vector<plugin_edge> edges;
    std::vector<std::string> exported_outputs;
    std::vector<std::string> required_tools;
    std::vector<std::string> system_dependencies;
};

// ---------------------------------------------------------------------------
// charset laws
// ---------------------------------------------------------------------------

// Rule names go into build.ninja syntax verbatim: [A-Za-z0-9_-]+ only.
inline bool is_valid_rule_name(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    return true;
}

// Ninja variable names (the per-edge `key = value` lines): [A-Za-z0-9_]+.
// A space in a key would reshape the generated file; that dies HERE.
inline bool is_valid_var_name(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return false;
    return true;
}

// A CR/LF inside any string field would inject a line into build.ninja.
inline bool has_newline(const std::string& s) {
    return s.find('\n') != std::string::npos ||
           s.find('\r') != std::string::npos;
}

// vcpm's own rule namespace: a plugin rule may not shadow it.
inline bool is_builtin_rule_name(const std::string& name) {
    return name == "cxx" || name == "ar" || name == "link" ||
           name == "solink" || name.rfind("custom_", 0) == 0;
}

// ---------------------------------------------------------------------------
// PATH plumbing (native, no shell: the hermetic law)
// ---------------------------------------------------------------------------

inline std::vector<std::string> path_entries() {
    std::vector<std::string> entries;
    const char* path = getenv("PATH");
    if (!path) return entries;
    std::string cur;
    for (const char* p = path;; ++p) {
        if (*p == ':' || *p == '\0') {
            if (!cur.empty()) entries.push_back(cur);
            cur.clear();
            if (*p == '\0') break;
        } else {
            cur.push_back(*p);
        }
    }
    return entries;
}

inline bool is_executable_file(const std::string& p) {
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return access(p.c_str(), X_OK) == 0;
}

// The bare-name resolution: vcpm-plugin-<name> somewhere on PATH. Empty when
// nowhere — the caller turns that into the honest diagnostic.
inline std::string find_on_path(const std::string& exe_name) {
    for (const auto& dir : path_entries()) {
        const std::string candidate = dir + "/" + exe_name;
        if (is_executable_file(candidate)) return candidate;
    }
    return {};
}

// ---------------------------------------------------------------------------
// resolution of a declared plugin entry
// ---------------------------------------------------------------------------

struct resolution {
    bool ok = false;
    std::string path;    // absolute, when ok
    std::string error;   // the honest diagnostic, when !ok
};

inline resolution resolve_decl(const manifest::plugin_decl& decl,
                               const std::string& root) {
    resolution r;
    if (!decl.path_form) {
        const std::string exe_name = "vcpm-plugin-" + decl.name;
        const std::string found = find_on_path(exe_name);
        if (found.empty()) {
            r.error = "plugin \"" + decl.name + "\": " + exe_name +
                      " not found on PATH";
            return r;
        }
        r.ok = true;
        r.path = found;
        return r;
    }
    // Path form: repo-relative (root-relative) executable. An absolute entry
    // survives the join as-is (std::filesystem semantics).
    const std::string candidate =
        (std::filesystem::path(root) / decl.entry).string();
    struct stat st;
    if (stat(candidate.c_str(), &st) != 0) {
        r.error = "plugin \"" + decl.name + "\": \"" + decl.entry +
                  "\" not found (resolved to " + candidate + ")";
        return r;
    }
    if (!S_ISREG(st.st_mode) || access(candidate.c_str(), X_OK) != 0) {
        r.error = "plugin \"" + decl.name + "\": \"" + decl.entry +
                  "\" is not an executable file";
        return r;
    }
    r.ok = true;
    r.path = std::filesystem::absolute(candidate).lexically_normal().string();
    return r;
}

// ---------------------------------------------------------------------------
// the stdin payload
// ---------------------------------------------------------------------------

inline std::string uname_os() {
    struct utsname u {};
    if (uname(&u) != 0) return "unknown";
    return u.sysname;
}

inline std::string uname_arch() {
    struct utsname u {};
    if (uname(&u) != 0) return "unknown";
    return u.machine;
}

// -I/-L token extraction: pkg-config-shaped flag strings → bare dirs, sorted
// and duplicate-free (the payload's depsIncludeDirs/depsLibDirs). Two spellings
// exist in the wild: attached ("-Ifoo/bar") and separated ("-I foo/bar").
// A non-flag token never contributes.
inline std::vector<std::string> extract_flag_dirs(
    const std::vector<std::string>& flag_strings, const std::string& prefix) {
    std::vector<std::string> dirs;
    for (const auto& fs : flag_strings) {
        std::vector<std::string> toks;
        {
            std::istringstream is(fs);
            std::string tok;
            while (is >> tok) toks.push_back(tok);
        }
        for (size_t i = 0; i < toks.size(); ++i) {
            const std::string& tok = toks[i];
            if (tok.rfind(prefix, 0) != 0) continue;
            if (tok.size() > prefix.size()) {
                dirs.push_back(tok.substr(prefix.size()));
            } else if (i + 1 < toks.size()) {
                // "-I" as its own token: the dir is the NEXT token.
                dirs.push_back(toks[i + 1]);
            }
        }
    }
    std::sort(dirs.begin(), dirs.end());
    dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
    return dirs;
}

struct payload_opts {
    std::string project_root; // absolute, normalized
    std::string build_dir;     // absolute
    std::string target_name;
    const nlohmann::json* config = nullptr; // the RAW target object
    int optimize_level = -1;                 // -1 → JSON null (honesty)
    std::vector<std::string> dep_cflags;    // raw pkg-config cflags strings
    std::vector<std::string> dep_libs;      // raw pkg-config libs strings
    // V24-R7: the resolved config's env values (env-var name → resolved
    // value), overlaid onto context.env. The caller resolves NON-
    // INTERACTIVELY (env > .vcpmrc > default); the process env wins where
    // they collide, so the overlay is a no-op on a live env var.
    std::map<std::string, std::string> config_env;
};

inline nlohmann::json build_payload(const payload_opts& opts) {
    nlohmann::json env = nlohmann::json::object();
    for (char** e = environ; e && *e; ++e) {
        const std::string entry(*e);
        const size_t eq = entry.find('=');
        if (eq == std::string::npos) continue; // malformed; honesty: skip
        env[entry.substr(0, eq)] = entry.substr(eq + 1);
    }
    // V24-R7: the resolved config feeds context.env — a declared config
    // entry's env var, answered by .vcpmrc (or env/default), rides the
    // payload. The process env wins where they collide (resolve already
    // consulted env first, so the overlay is a no-op on a live var).
    for (const auto& [name, value] : opts.config_env) env[name] = value;
    nlohmann::json payload = {
        {"api_version", api_version},
        {"project_root", opts.project_root},
        {"build_dir", opts.build_dir},
        {"target_name", opts.target_name},
        {"config", opts.config ? *opts.config : nlohmann::json::object()},
        {"context",
         {{"os", uname_os()},
          {"arch", uname_arch()},
          {"triplet", ""}, // honest empty until a vcpkg channel demands it
          {"optimize_level",
           opts.optimize_level >= 0
               ? nlohmann::json(opts.optimize_level)
               : nlohmann::json()},
          {"depsIncludeDirs", extract_flag_dirs(opts.dep_cflags, "-I")},
          {"depsLibDirs", extract_flag_dirs(opts.dep_libs, "-L")},
          {"env", env}}},
    };
    return payload;
}

// ---------------------------------------------------------------------------
// invocation: fork+execvp, separate capture pipes, poll pump, waitpid
// ---------------------------------------------------------------------------

struct invocation_result {
    bool spawned = false; // false → exec never happened (errno preserved)
    int exit_code = -1;
    int term_signal = 0; // 0 when exited normally
    std::string out;     // plugin stdout, verbatim
    std::string err;     // plugin stderr, verbatim
    std::string error;   // spawn-level failure, when !spawned
};

inline invocation_result invoke_plugin(const std::string& exe,
                                       const std::string& stdin_data,
                                       const std::string& cwd) {
    invocation_result res;
    int in_pipe[2], out_pipe[2], err_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        res.error = std::string("pipe failed: ") + std::strerror(errno);
        return res;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        res.error = std::string("fork failed: ") + std::strerror(errno);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        return res;
    }
    if (pid == 0) {
        // Child: wire the pipes, anchor the cwd at the project root (so a
        // plugin's relative file operations land where ninja's would), exec.
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        if (!cwd.empty()) {
            if (chdir(cwd.c_str()) != 0) {
                const std::string msg =
                    "vcpm: plugin chdir failed: " + cwd + ": " +
                    std::strerror(errno) + "\n";
                ssize_t ignored = write(STDERR_FILENO, msg.data(), msg.size());
                (void)ignored;
                _exit(127);
            }
        }
        char* argv[] = {const_cast<char*>(exe.c_str()), nullptr};
        execvp(exe.c_str(), argv);
        const std::string msg =
            std::string("vcpm: plugin exec failed: ") + exe + ": " +
            std::strerror(errno) + "\n";
        ssize_t ignored = write(STDERR_FILENO, msg.data(), msg.size());
        (void)ignored;
        _exit(127);
    }
    // Parent: the child's ends are closed here; ours stay open for the pump.
    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);

    // SIGPIPE hygiene: a plugin that exits without reading stdin would kill
    // vcpm via the default disposition. Block it for the parent's pumps only
    // (the child forked BEFORE this point keeps the default — its business).
    sigset_t old_mask, block_pipe;
    sigemptyset(&block_pipe);
    sigaddset(&block_pipe, SIGPIPE);
    const bool have_sigmask = sigprocmask(SIG_BLOCK, &block_pipe, &old_mask) == 0;

    // The pump: stdin is write-only from here; stdout/stderr are read to EOF.
    // poll() keeps all three moving — no deadlock when the payload exceeds a
    // pipe buffer and the plugin fills its stdout while we fill our stdin.
    struct pollfd pfds[3] = {
        {in_pipe[1], POLLOUT, 0},
        {out_pipe[0], POLLIN, 0},
        {err_pipe[0], POLLIN, 0},
    };
    bool stdin_done = false;
    // The stdin write end must CLOSE the moment the payload is fully written:
    // the child sees EOF and proceeds. Holding it open while we wait for the
    // child's stdout EOF is the classic two-way pipe deadlock.
    auto finish_stdin = [&]() {
        if (stdin_done) return;
        stdin_done = true;
        if (in_pipe[1] >= 0) {
            close(in_pipe[1]);
            in_pipe[1] = -1;
        }
        pfds[0].fd = -1;
        pfds[0].events = 0;
        pfds[0].revents = 0;
    };
    bool out_eof = false, err_eof = false;
    size_t sent = 0;
    char buf[65536];
    while (!(stdin_done && out_eof && err_eof)) {
        const int rc = poll(pfds, 3, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            res.error = std::string("poll failed: ") + std::strerror(errno);
            break;
        }
        if (pfds[0].fd >= 0 &&
            (pfds[0].revents & (POLLOUT | POLLERR | POLLNVAL))) {
            const ssize_t n = write(in_pipe[1], stdin_data.data() + sent,
                                    stdin_data.size() - sent);
            if (n < 0 && errno == EINTR) {
                // Interrupted write: retry on the next poll round.
            } else if (n <= 0) {
                // EPIPE: the plugin exited without reading stdin. Honest note,
                // not a crash; the exit code still decides.
                finish_stdin();
            } else {
                sent += static_cast<size_t>(n);
                if (sent == stdin_data.size()) finish_stdin();
            }
        }
        for (int i = 1; i <= 2; ++i) {
            if (pfds[i].fd < 0) continue;
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                const ssize_t n = read(pfds[i].fd, buf, sizeof buf);
                if (n > 0) {
                    std::string& sink = (i == 1) ? res.out : res.err;
                    sink.append(buf, static_cast<size_t>(n));
                } else if (n == 0) {
                    if (i == 1) out_eof = true;
                    else err_eof = true;
                    pfds[i].fd = -1;
                    pfds[i].events = 0;
                    pfds[i].revents = 0;
                } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    if (i == 1) out_eof = true;
                    else err_eof = true;
                    pfds[i].fd = -1;
                    pfds[i].events = 0;
                    pfds[i].revents = 0;
                }
            }
        }
    }
    if (have_sigmask) sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    if (in_pipe[1] >= 0) close(in_pipe[1]);
    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status)) {
        res.spawned = true;
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.spawned = true;
        res.term_signal = WTERMSIG(status);
        res.exit_code = -1;
    } else {
        res.spawned = true;
        res.exit_code = -1;
    }
    return res;
}

// ---------------------------------------------------------------------------
// the closed response schema
// ---------------------------------------------------------------------------

// Validates one plugin response and produces the plan. Errors are collected,
// never thrown (the total-parser law, wire edition); every diagnostic is
// prefixed `plugin "<name>" response: ` by the caller.
inline bool validate_response(const std::string& plugin_name,
                              const std::string& target_name,
                              const nlohmann::json& resp,
                              plugin_plan& plan,
                              std::vector<std::string>& errors) {
    auto fail = [&](const std::string& detail) {
        errors.push_back("plugin \"" + plugin_name + "\" response: " + detail);
    };
    if (!resp.is_object()) {
        fail("response must be a JSON object");
        return false;
    }
    // Closed top level.
    static const std::vector<std::string> known = {
        "api_version", "rules", "edges", "exported_outputs",
        "required_tools", "system_dependencies"};
    for (auto it = resp.begin(); it != resp.end(); ++it) {
        bool ok = false;
        for (const auto& k : known)
            if (k == it.key()) { ok = true; break; }
        if (!ok)
            fail("unknown field \"" + std::string(it.key()) +
                 "\" (response fields: api_version, rules, edges, "
                 "exported_outputs, required_tools, system_dependencies)");
    }
    if (!resp.contains("api_version")) {
        fail("missing required field \"api_version\"");
    } else if (!resp["api_version"].is_number_integer() ||
               resp["api_version"].get<int>() != api_version) {
        fail("field \"api_version\" must be the integer 1 (got " +
             resp["api_version"].dump() + ")");
    }

    plan = plugin_plan{};
    plan.plugin_name = plugin_name;
    plan.target_name = target_name;

    // rules: required array of {name, command, description?}
    std::map<std::string, const nlohmann::json*> rule_by_name;
    if (!resp.contains("rules")) {
        fail("missing required field \"rules\"");
    } else if (!resp["rules"].is_array()) {
        fail("field \"rules\" must be an array");
    } else {
        for (const auto& rule : resp["rules"]) {
            if (!rule.is_object()) {
                fail("rule entry must be an object");
                continue;
            }
            for (auto it = rule.begin(); it != rule.end(); ++it) {
                const std::string k = it.key();
                if (k != "name" && k != "command" && k != "description")
                    fail("unknown field \"" + k +
                         "\" in rule (rule fields: name, command, description)");
            }
            if (!rule.contains("name") || !rule["name"].is_string()) {
                fail("rule is missing required string field \"name\"");
                continue;
            }
            if (!rule.contains("command") || !rule["command"].is_string()) {
                fail("rule \"" + rule["name"].get<std::string>() +
                     "\" is missing required string field \"command\"");
                continue;
            }
            const std::string rname = rule["name"].get<std::string>();
            if (!is_valid_rule_name(rname)) {
                fail("rule name \"" + rname +
                     "\" is invalid (rule names must match [A-Za-z0-9_-]+)");
                continue;
            }
            if (is_builtin_rule_name(rname)) {
                fail("rule \"" + rname +
                     "\" shadows a vcpm built-in rule namespace (cxx, ar, "
                     "link, solink, custom_*)");
                continue;
            }
            const std::string command = rule["command"].get<std::string>();
            if (has_newline(command)) {
                fail("rule \"" + rname +
                     "\" command contains a newline (build.ninja lines are "
                     "atomic; a plugin command must be one line)");
                continue;
            }
            plugin_rule pr;
            pr.name = rname;
            pr.command = command;
            pr.plugin = plugin_name;
            pr.target = target_name;
            if (rule.contains("description")) {
                if (!rule["description"].is_string()) {
                    fail("rule \"" + rname +
                         "\": field \"description\" must be a string");
                    continue;
                }
                pr.description = rule["description"].get<std::string>();
                if (has_newline(pr.description)) {
                    fail("rule \"" + rname +
                         "\": description contains a newline");
                    continue;
                }
            }
            auto [it2, inserted] = rule_by_name.emplace(rname, &rule);
            if (!inserted) {
                // Same rule name twice in ONE response: identical definitions
                // collapse; conflicting ones die now, not in ninja.
                const nlohmann::json& prev = *it2->second;
                if (prev.contains("command") &&
                    prev["command"].get<std::string>() != pr.command)
                    fail("rule \"" + rname +
                         "\" is defined twice with conflicting commands");
                continue;
            }
            plan.rules.push_back(pr);
        }
    }

    // edges: required array of {outputs, rule, inputs?, vars?}
    if (!resp.contains("edges")) {
        fail("missing required field \"edges\"");
    } else if (!resp["edges"].is_array()) {
        fail("field \"edges\" must be an array");
    } else {
        for (const auto& edge : resp["edges"]) {
            if (!edge.is_object()) {
                fail("edge entry must be an object");
                continue;
            }
            for (auto it = edge.begin(); it != edge.end(); ++it) {
                const std::string k = it.key();
                if (k != "outputs" && k != "rule" && k != "inputs" && k != "vars")
                    fail("unknown field \"" + k +
                         "\" in edge (edge fields: outputs, rule, inputs, vars)");
            }
            plugin_edge pe;
            bool edge_ok = true;
            if (!edge.contains("outputs") || !edge["outputs"].is_array() ||
                edge["outputs"].empty()) {
                fail("edge is missing required non-empty array \"outputs\"");
                edge_ok = false;
            } else {
                for (const auto& o : edge["outputs"]) {
                    if (!o.is_string()) {
                        fail("edge outputs must be strings");
                        edge_ok = false;
                        break;
                    }
                    if (has_newline(o.get<std::string>())) {
                        fail("edge output contains a newline");
                        edge_ok = false;
                        break;
                    }
                    pe.outputs.push_back(o.get<std::string>());
                }
            }
            if (!edge.contains("rule") || !edge["rule"].is_string()) {
                fail("edge is missing required string field \"rule\"");
                edge_ok = false;
            } else {
                pe.rule = edge["rule"].get<std::string>();
                if (rule_by_name.find(pe.rule) == rule_by_name.end())
                    fail("edge references rule \"" + pe.rule +
                         "\", which this response does not declare");
            }
            if (edge.contains("inputs")) {
                if (!edge["inputs"].is_array()) {
                    fail("edge field \"inputs\" must be an array");
                    edge_ok = false;
                } else {
                    for (const auto& in : edge["inputs"]) {
                        if (!in.is_string()) {
                            fail("edge inputs must be strings");
                            edge_ok = false;
                            break;
                        }
                        if (has_newline(in.get<std::string>())) {
                            fail("edge input contains a newline");
                            edge_ok = false;
                            break;
                        }
                        pe.inputs.push_back(in.get<std::string>());
                    }
                }
            }
            if (edge.contains("vars")) {
                if (!edge["vars"].is_object()) {
                    fail("edge field \"vars\" must be an object of strings");
                    edge_ok = false;
                } else {
                    for (auto it = edge["vars"].begin(); it != edge["vars"].end();
                         ++it) {
                        if (!is_valid_var_name(it.key())) {
                            fail("edge vars key \"" + it.key() +
                                 "\" is not a valid ninja variable name "
                                 "([A-Za-z0-9_]+)");
                            edge_ok = false;
                            break;
                        }
                        if (!it.value().is_string()) {
                            fail("edge vars values must be strings (key \"" +
                                 it.key() + "\")");
                            edge_ok = false;
                            break;
                        }
                        const std::string v = it.value().get<std::string>();
                        if (has_newline(v)) {
                            fail("edge var \"" + it.key() +
                                 "\" contains a newline");
                            edge_ok = false;
                            break;
                        }
                        pe.vars[it.key()] = v;
                    }
                }
            }
            if (edge_ok) plan.edges.push_back(std::move(pe));
        }
    }

    // exported_outputs: required array of strings.
    if (!resp.contains("exported_outputs")) {
        fail("missing required field \"exported_outputs\"");
    } else if (!resp["exported_outputs"].is_array()) {
        fail("field \"exported_outputs\" must be an array");
    } else {
        for (const auto& o : resp["exported_outputs"]) {
            if (!o.is_string()) {
                fail("exported_outputs entries must be strings");
                break;
            }
            if (has_newline(o.get<std::string>())) {
                fail("exported output contains a newline");
                break;
            }
            plan.exported_outputs.push_back(o.get<std::string>());
        }
    }

    // required_tools: optional array of strings.
    if (resp.contains("required_tools")) {
        if (!resp["required_tools"].is_array()) {
            fail("field \"required_tools\" must be an array");
        } else {
            for (const auto& t : resp["required_tools"]) {
                if (!t.is_string()) {
                    fail("required_tools entries must be strings");
                    break;
                }
                plan.required_tools.push_back(t.get<std::string>());
            }
        }
    }

    // system_dependencies: optional array of strings, obeying the V6 knowledge
    // table — the capability names live there and NOWHERE else.
    if (resp.contains("system_dependencies")) {
        if (!resp["system_dependencies"].is_array()) {
            fail("field \"system_dependencies\" must be an array");
        } else {
            for (const auto& s : resp["system_dependencies"]) {
                if (!s.is_string()) {
                    fail("system_dependencies entries must be strings");
                    break;
                }
                const std::string cap = s.get<std::string>();
                if (!hostdeps::is_known_capability(cap)) {
                    fail("system_dependencies names \"" + cap +
                         "\", which is not a known capability (the knowledge "
                         "table is the only home of capability names)");
                    continue;
                }
                plan.system_dependencies.push_back(cap);
            }
        }
    }

    return errors.empty();
}

// ---------------------------------------------------------------------------
// cross-plan rule merge (the shared rule namespace, law 4)
// ---------------------------------------------------------------------------

// Plans arrive ordered by target name (the caller's duty — determinism is a
// law). Identical (name, command) definitions collapse to one rule; same name
// with conflicting commands dies HERE, at generation time, naming the rule and
// the two plugins — not as a ninja "variable/reset" mystery. Built-in shadowing
// is already dead per-response (is_builtin_rule_name in validate_response);
// this pass settles plugin-vs-plugin.
inline std::vector<plugin_rule> merge_rules(const std::vector<plugin_plan>& plans,
                                            std::vector<std::string>& errors) {
    std::vector<plugin_rule> merged;
    std::map<std::string, const plugin_rule*> seen;
    for (const auto& plan : plans) {
        for (const auto& rule : plan.rules) {
            auto it = seen.find(rule.name);
            if (it == seen.end()) {
                seen.emplace(rule.name, &rule);
                merged.push_back(rule);
                continue;
            }
            if (it->second->command != rule.command) {
                errors.push_back("rule \"" + rule.name +
                                 "\" is defined twice with conflicting commands"
                                 " (plugins \"" +
                                 it->second->plugin + "\" and \"" +
                                 rule.plugin + "\")");
            }
        }
    }
    return merged;
}

} // namespace vcpm::plugins