// tests/harness.hpp — vcpm's zero-dependency assertion harness.
//
// The bootstrap build stays dependency-free: one vendored header (nlohmann),
// a C++20 compiler, make. This harness is the whole test framework until
// someone earns the right to a bigger one.
//
// Every CHECK is evidence: failures print file:line so the ledger stays honest.
#pragma once

#include <cstdio>
#include <string>

namespace harness {

inline int checks = 0;
inline int failures = 0;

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