// src/vcpm/sha1.hpp — V20: SHA-1 (FIPS 180-4), the UUIDv5 engine.
//
// Why SHA-1 when SHA-256 already lives here: RFC 4122 §4.3 DEFINES UUIDv5
// over SHA-1 — the version is not a choice, it is the standard's own recipe
// for deterministic namespaced IDs. Collision resistance is not the job;
// DETERMINISM is, and SHA-1 is deterministic exactly like its bigger cousin.
// Same posture as sha256.hpp: a header, not libcrypto — vcpm is a
// single-binary tool with zero runtime dependencies, and the IDE export's
// GUIDs must be computable everywhere vcpm runs. The NIST/RFC vectors are
// pinned in tests/test_v20_export.cpp ("", "abc", the 56-byte boundary
// case) — the implementation is evidence, not faith.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace vcpm::sha1 {

namespace detail {

// FIPS 180-4 §4.2: one 64-byte block, five 32-bit words of state, 80 rounds
// across four round functions (Ch / Parity / Maj / Parity). Not folklore —
// the standard, line for line.
inline void compress(std::uint32_t h[5], const unsigned char* block) {
    std::uint32_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = (std::uint32_t(block[i * 4]) << 24) |
               (std::uint32_t(block[i * 4 + 1]) << 16) |
               (std::uint32_t(block[i * 4 + 2]) << 8) |
               std::uint32_t(block[i * 4 + 3]);
    for (int i = 16; i < 80; ++i) {
        const std::uint32_t t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
        w[i] = (t << 1) | (t >> 31);
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        std::uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        const std::uint32_t tmp =
            ((a << 5) | (a >> 27)) + f + e + k + w[i];
        e = d;
        d = c;
        c = (b << 30) | (b >> 2);
        b = a;
        a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

} // namespace detail

// The digest as 40 lowercase hex chars. The message is COPIED into a
// padded buffer (the sacred law: input bytes are never mutated — a
// const-cast-then-pad trick would be a heisenbug waiting for a caller).
inline std::string hex(std::string_view data) {
    std::uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu,
                          0x10325476u, 0xC3D2E1F0u};
    const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
    std::string buf(data);
    buf.push_back(static_cast<char>(0x80));
    while (buf.size() % 64 != 56) buf.push_back('\0');
    for (int i = 7; i >= 0; --i)
        buf.push_back(
            static_cast<char>((bit_len >> (i * 8)) & 0xFFu));
    for (size_t off = 0; off < buf.size(); off += 64)
        detail::compress(h,
                         reinterpret_cast<const unsigned char*>(
                             buf.data() + off));
    char out[41];
    std::snprintf(out, sizeof out, "%08x%08x%08x%08x%08x", h[0], h[1], h[2],
                  h[3], h[4]);
    return std::string(out, 40);
}

} // namespace vcpm::sha1