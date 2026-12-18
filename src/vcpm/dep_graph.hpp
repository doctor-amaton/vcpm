// src/vcpm/dep_graph.hpp — V21: THE TRANSITIVE GRAPH LEDGER.
//
// The diamond law's brain: one package NAME, one VERSION (the C/C++
// single-symbol law — two versions of lib-core can never coexist in one
// binary). The ledger tracks every resolved git-channel package — url,
// resolved commit evidence, the demanded pin, the provenance chain — and
// judges each new demand against it:
//
//   CONVERGE — same url + compatible pin (the resolved commit, or an
//              unpinned edge deferring to the ledger): the graph dedups,
//              the target lowers ONCE.
//   OVERRIDE — the entry came from the ROOT: the root's declaration is the
//              explicit override for the entire graph (the Commander's
//              ruling — Cargo/npm law); a transitive pin conflict yields.
//   CONFLICT — different commits or different urls with no root authority:
//              fail fast, naming BOTH provenance chains. Identity (url) is
//              never negotiable; a root override settles PINS, never urls.
//
// THE PURITY LAW: the ledger does NO I/O — no git, no filesystem. The
// caller resolves pins to commits (git's own words) before asking; the
// ledger judges. The provenance chains are package-name paths ("rootproj
// -> lib-a -> lib-core"), built by the merger's stack.
#pragma once

#include <map>
#include <string>
#include <vector>

namespace vcpm::dep_graph {

struct resolution {
    std::string url;                 // the repository identity
    std::string rev;                 // resolved commit evidence ("" = offline: the vendored bytes ARE the truth, unverifiable by design)
    std::string pin;                 // the demanded pin at first resolution ("" = unpinned)
    std::vector<std::string> chain;  // provenance: package names root → … → name
    bool from_root = false;          // root authority: settles pin conflicts
};

struct demand {
    std::string url;
    std::string pin;         // the original pin, for the message ("" = unpinned)
    std::string pin_sha;     // the commit the pin DEMANDS ("" = unpinned; the caller resolved tags)
    std::vector<std::string> chain; // this demand's provenance
};

enum class verdict { converge, override, conflict };

class ledger {
public:
    bool has(const std::string& name) const {
        return entries_.count(name) > 0;
    }

    // Seed a ROOT-authority resolution (the root's own git channel, already
    // cloned + checked out by the caller's resolve law). The chain names the
    // root package first — the provenance law's own shape.
    void seed_root(const std::string& name, const std::string& url,
                   const std::string& rev,
                   const std::vector<std::string>& chain) {
        resolution r;
        r.url = url;
        r.rev = rev;
        r.chain = chain;
        r.from_root = true;
        entries_[name] = std::move(r);
    }

    // Record a fresh transitive resolution (the caller cloned it).
    void record(const std::string& name, const std::string& url,
                const std::string& rev, const std::string& pin,
                const std::vector<std::string>& chain) {
        resolution r;
        r.url = url;
        r.rev = rev;
        r.pin = pin;
        r.chain = chain;
        entries_[name] = std::move(r);
    }

    static std::string chain_str(const std::vector<std::string>& chain) {
        std::string s;
        for (size_t i = 0; i < chain.size(); ++i) {
            if (i) s += " -> ";
            s += chain[i];
        }
        return s;
    }

    // Judge a demand against the ledger. An UNKNOWN name is the caller's
    // business (fresh → clone + record); the verdicts here are for entries
    // that already exist. The message is origin-free (the CLI prefixes).
    verdict check(const std::string& name, const demand& d,
                  std::string& conflict_msg) {
        const auto it = entries_.find(name);
        if (it == entries_.end()) return verdict::converge;
        const resolution& e = it->second;

        // IDENTITY IS NOT VERSION: different urls for one name die — even
        // against root authority (the Commander's ruling's own parenthetical).
        if (d.url != e.url) {
            conflict_msg =
                "\"" + name + "\": diamond conflict — " + chain_str(e.chain) +
                "@" + e.url + " vs " + chain_str(d.chain) + "@" + d.url +
                ": different repository URLs for one package name";
            return verdict::conflict;
        }
        // The offline lane: the vendored bytes are the truth, unverifiable
        // by design — every demand converges on them.
        if (e.rev.empty()) return verdict::converge;
        // ROOT AUTHORITY: the root's declaration settles pin conflicts.
        if (e.from_root) return verdict::override;
        // An unpinned edge defers to the ledger (the lock's law, transitive).
        if (d.pin_sha.empty()) return verdict::converge;
        // The same commit: convergence (the diamond's happy path).
        if (d.pin_sha == e.rev) return verdict::converge;
        // Two different commits: the fail-fast conflict, both chains named.
        const std::string pin_a = e.pin.empty() ? e.rev : e.pin;
        const std::string pin_b = d.pin.empty() ? d.pin_sha : d.pin;
        conflict_msg =
            "\"" + name + "\": diamond conflict — " + chain_str(e.chain) +
            "@" + pin_a + " vs " + chain_str(d.chain) + "@" + pin_b +
            ": one package, one version (the C/C++ single-symbol law); "
            "settle it with a root-level declaration";
        return verdict::conflict;
    }

private:
    std::map<std::string, resolution> entries_;
};

} // namespace vcpm::dep_graph