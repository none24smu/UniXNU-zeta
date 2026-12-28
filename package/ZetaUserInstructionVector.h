// SPDX-License-Identifier: MIT
// The Armv8.2 SHA-3 and SHA-512 instructions, which every Apple chip since the A13 has and this one does not. Programs that ask the
// system first never meet them; fairplayd uses them without asking. The vector registers are an array of 32 pairs, low half first.
#pragma once
#include <stdint.h>
static inline uint64_t zeta_ror64(uint64_t x, unsigned n) { return n ? x >> n | x << (64 - n) : x; }
// 1 when the word was one of them and its result is in registers[Rd]; 0 leaves everything as it was.
static inline int ZetaUserInstructionVector(uint32_t word, uint64_t (*registers)[2]) {
    const unsigned rd = word & 31, rn = word >> 5 & 31, ra = word >> 10 & 31, rm = word >> 16 & 31;
    const uint64_t d0 = registers[rd][0], d1 = registers[rd][1], n0 = registers[rn][0], n1 = registers[rn][1];
    const uint64_t m0 = registers[rm][0], m1 = registers[rm][1], a0 = registers[ra][0], a1 = registers[ra][1];
    uint64_t lo, hi;
#define ZETA_SIGMA(x, a, b, c) (zeta_ror64(x, a) ^ zeta_ror64(x, b) ^ zeta_ror64(x, c))
    if ((word & 0xffe08000u) == 0xce000000u) { lo = n0 ^ m0 ^ a0; hi = n1 ^ m1 ^ a1; }                                     // EOR3
    else if ((word & 0xffe08000u) == 0xce200000u) { lo = n0 ^ (m0 & ~a0); hi = n1 ^ (m1 & ~a1); }                          // BCAX
    else if ((word & 0xffe0fc00u) == 0xce608c00u) { lo = n0 ^ zeta_ror64(m0, 63); hi = n1 ^ zeta_ror64(m1, 63); }          // RAX1
    else if ((word & 0xffe00000u) == 0xce800000u) {                                                                        // XAR
        const unsigned by = word >> 10 & 63;
        lo = zeta_ror64(n0 ^ m0, by); hi = zeta_ror64(n1 ^ m1, by);
    } else if ((word & 0xffe0fc00u) == 0xce608000u) {                                                                      // SHA512H
        hi = ((m1 & n0) ^ (~m1 & n1)) + ZETA_SIGMA(m1, 14, 18, 41) + d1;
        const uint64_t next = hi + m0;
        lo = ((next & m1) ^ (~next & n0)) + ZETA_SIGMA(next, 14, 18, 41) + d0;
    } else if ((word & 0xffe0fc00u) == 0xce608400u) {                                                                      // SHA512H2
        hi = ((n0 & m1) ^ (n0 & m0) ^ (m1 & m0)) + ZETA_SIGMA(m0, 28, 34, 39) + d1;
        lo = ((hi & m0) ^ (hi & m1) ^ (m1 & m0)) + ZETA_SIGMA(hi, 28, 34, 39) + d0;
    } else if ((word & 0xffe0fc00u) == 0xce608800u) {                                                                      // SHA512SU1
        hi = d1 + (zeta_ror64(n1, 19) ^ zeta_ror64(n1, 61) ^ n1 >> 6) + m1;
        lo = d0 + (zeta_ror64(n0, 19) ^ zeta_ror64(n0, 61) ^ n0 >> 6) + m0;
    } else if ((word & 0xfffffc00u) == 0xcec08000u) {                                                                      // SHA512SU0
        lo = d0 + (zeta_ror64(d1, 1) ^ zeta_ror64(d1, 8) ^ d1 >> 7);
        hi = d1 + (zeta_ror64(n0, 1) ^ zeta_ror64(n0, 8) ^ n0 >> 7);
    } else return 0;
#undef ZETA_SIGMA
    registers[rd][0] = lo; registers[rd][1] = hi;
    return 1;
}
