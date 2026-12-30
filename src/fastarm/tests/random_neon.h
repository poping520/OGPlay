#pragma once

#include "neon.h"
#include "random_program.h"

#include <bit>

namespace fastarm::test {

inline std::uint32_t RandomNeon(Random& random) {
    for (;;) {
        const auto word = 0xF2000000U | (random.Next() & 0x1FFFFFF);
        if (DecodeNeon(word).op != NeonOp::Invalid) return word;
    }
}

// Convert an A32 SIMD or coprocessor instruction to the in-memory order of a T32 pair.
inline std::uint32_t EncodeNeon(std::uint32_t w, bool thumb) {
    if (!thumb) return w;
    if (w >> 25 == 0x79) w = 0xEF000000U | (w & 0xFFFFFF) | ((w & 0x1000000) << 4);
    if (w >> 24 == 0xF4) w = 0xF9000000U | (w & 0xFFFFFF);
    return std::rotl(w, 16);
}

}  // namespace fastarm::test
