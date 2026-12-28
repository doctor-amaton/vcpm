// tests/harness.hpp — vcpm's zero-dependency assertion harness.
//
// The bootstrap build stays dependency-free: one vendored header (nlohmann),
// a C++20 compiler, make. This harness is the whole test framework until
// someone earns the right to a bigger one.
//
// Every CHECK is evidence: failures print file:line so the ledger stays honest.
#pragma once

// unistd.h: mkdtemp's home on Apple's libc (glibc declares it in stdlib.h —
// the host's own word, never assumed).
#include <unistd.h>

#include <sys/utsname.h>

#include <cstdio>
#include <string>

namespace harness {

inline int checks = 0;
inline int failures = 0;

// The host's OWN os word — vcpm's when-block predicate axis IS uname -s,
// lowered (cli_util's probe_platform: "the platform's OWN words... nothing
// is hardcoded about WHERE vcpm runs"). A fixture pinning a MATCHING block
// must ride the host's own word, never a hardcoded guess: the box answers
// "darwin" on a Mac, and a "linux" block there folds NOTHING.
inline std::string host_os_word() {
    struct utsname buf {};
    if (::uname(&buf) != 0) return std::string();
    std::string s = buf.sysname;
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return s;
}

inline void check(bool ok, const char* file, int line, const std::string& what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s:%d: %s\n", file, line, what.c_str());
    }
}

inline int summary(const char* suite) {
    std::printf("%s: %d checks, %d failures\n", suite, checks, failures);
    return failures == 0 ? 0 : 1;
}

} // namespace harness

#define CHECK(cond) harness::check(static_cast<bool>(cond), __FILE__, __LINE__, #cond)

#define CHECK_EQ(a, b) harness::check((a) == (b), __FILE__, __LINE__, #a " == " #b)

#define CHECK_MSG(cond, msg) harness::check(static_cast<bool>(cond), __FILE__, __LINE__, msg)