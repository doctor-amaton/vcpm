// src/vcpm/sha256.hpp — V12: SHA-256 (FIPS 180-4), the receipt's truth serum.
//
// Why a header and not libcrypto: vcpm is a single-binary tool with ZERO
// runtime dependencies beyond the toolchain; the install receipt's SHA-256
// column must be computable everywhere vcpm runs. ~80 lines of FIPS 180-4
// buys that. The NIST vectors are pinned in tests/test_v12_prefix_install.cpp
// (empty string, "abc", the 448-bit example) — the implementation is
// evidence, not faith.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace vcpm::sha256 {

namespace detail {

// FIPS 180-4 §4.2.2: the first 32 bits of the fractional parts of the
// square roots of the first 8 primes. Not folklore — the standard.
inline constexpr std::uint32_t k_init[8] = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

// FIPS 180-4 §4.2.2: the first 32 bits of the fractional parts of the
// cube roots of the first 64 primes.
inline constexpr std::uint32_t k_round[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline std::uint32_t rotr(std::uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

struct context {
    std::uint32_t h[8];
    std::uint64_t bitlen = 0;          // total message bits, big-endian packed at final
    std::uint8_t block[64];             // current 64-byte block
    std::size_t fill = 0;               // bytes currently held in block
};

// FIPS 180-4 §6.1.1–6.1.3 + §6.2.2: the compression function on one block.
inline void transform(context& c, const std::uint8_t p[64]) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (std::uint32_t(p[4 * i]) << 24) |
               (std::uint32_t(p[4 * i + 1]) << 16) |
               (std::uint32_t(p[4 * i + 2]) << 8) |
               std::uint32_t(p[4 * i + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 =
            rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 =
            rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1; // modulo 2^32 by construction
    }
    std::uint32_t a = c.h[0], b = c.h[1], cc = c.h[2], d = c.h[3];
    std::uint32_t e = c.h[4], f = c.h[5], g = c.h[6], h = c.h[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t t1 = h + S1 + ch + k_round[i] + w[i];
        const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        const std::uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c.h[0] += a;
    c.h[1] += b;
    c.h[2] += cc;
    c.h[3] += d;
    c.h[4] += e;
    c.h[5] += f;
    c.h[6] += g;
    c.h[7] += h;
}

} // namespace detail

// The FIPS 180-4 §5.1 padding + §5.1.1 length encoding + the compression
// loop, collapsed to one callable. TOTAL: no allocation surprises, no throws
// on the happy path (std::string growth is the only failure mode, and it is
// the same one every other vcpm string builder shares).
inline std::string hex(std::string_view data) {
    detail::context c;
    for (int i = 0; i < 8; ++i) c.h[i] = detail::k_init[i];

    // FIPS 180-4 §5.1: the length field encodes the ORIGINAL message's bit
    // count — captured here, before any padding bits are counted.
    const std::uint64_t msg_bitlen = std::uint64_t(data.size()) * 8;

    const auto feed = [&](const std::uint8_t* p, std::size_t n) {
        c.bitlen += std::uint64_t(n) * 8;
        while (n > 0) {
            const std::size_t take =
                (n < 64 - c.fill) ? n : 64 - c.fill;
            for (std::size_t i = 0; i < take; ++i) c.block[c.fill++] = p[i];
            p += take;
            n -= take;
            if (c.fill == 64) {
                detail::transform(c, c.block);
                c.fill = 0;
            }
        }
    };
    feed(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());

    // Padding: 0x80, then zeros to 56 mod 64, then the 64-bit big-endian
    // bit length (FIPS 180-4 §5.1).
    std::uint8_t pad[128];
    const std::size_t pad_len =
        (c.fill < 56) ? (56 - c.fill) : (120 - c.fill);
    pad[0] = 0x80;
    for (std::size_t i = 1; i < pad_len; ++i) pad[i] = 0x00;
    feed(pad, pad_len);
    std::uint8_t lenbe[8];
    for (int i = 0; i < 8; ++i)
        lenbe[i] = std::uint8_t(msg_bitlen >> (56 - 8 * i));
    feed(lenbe, 8);

    char out[65];
    for (int i = 0; i < 8; ++i)
        std::snprintf(out + 8 * i, 9, "%08x", c.h[i]);
    out[64] = '\0';
    return std::string(out, 64);
}

} // namespace vcpm::sha256