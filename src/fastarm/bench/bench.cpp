#include "bench.h"

#include "machine.h"

#include "fastarm/cpu.h"
#include "../page_buffer.h"
#if FASTARM_BENCH_JIT
#include "fastarm/code_memory.h"

#include <array>
#include <atomic>
#include <barrier>
#include <numeric>
#include <thread>
#endif

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#include <atomic>
#include <cmath>
#pragma fp_contract(off)
// Only the host compilation of the shared C sources needs these spellings.
#define _Static_assert static_assert
#define __attribute__(attr) __declspec attr
#define __builtin_memcpy std::memcpy
#define __builtin_sqrtf std::sqrt
#else
#pragma STDC FP_CONTRACT OFF
#endif
namespace native {
#define GUEST(name) name
#include "guest/mixed.c"
// Clang-format would sort these: the second one relies on nothing from the first.
#include "guest/game.c"
#include "guest/vfp.c"
#include "guest/neon.c"
#if defined(_MSC_VER) && !defined(__clang__)
#undef _Static_assert
#undef __attribute__
#undef __builtin_memcpy
#undef __builtin_sqrtf
#endif
}  // namespace native

namespace fastarm::bench {
namespace {

#include "guest_programs.inc"

constexpr std::uint32_t kFootprintBase = 0x00100000;
constexpr std::uint32_t kFootprintFunctions = 2048;
constexpr std::uint32_t kSmallFootprintBase = 0x00180000;
constexpr std::uint32_t kSmallFootprintFunctions = 128;
constexpr std::uint32_t kFootprintBody = 14;
constexpr std::uint32_t kRepeatedFootprintBase = 0x00200000;
constexpr std::uint32_t kRepeats = 16;
constexpr std::uint32_t kShortFunction = kSmallFootprintBase + 4 * (5 + kSmallFootprintFunctions);
constexpr std::uint64_t kTickBudget = 50000;  // what an embedder may run at a time
constexpr std::uint32_t kSvcBase = 0x00500000;
constexpr std::uint32_t kWideBase = 0x01000000;
constexpr std::uint32_t kWideCopies = 16;
constexpr std::uint32_t kCopyStride = 0x10000;
// The same for Thumb. Bit 0 of an entry selects the instruction set.
constexpr std::uint32_t kThumbFootprintBase = 0x00300000;
constexpr std::uint32_t kThumbSmallFootprintBase = 0x00380000;
constexpr std::uint32_t kThumbRepeatedFootprintBase = 0x00400000;
constexpr std::uint32_t kThumbShortFunction = 0x00480000;
constexpr std::uint32_t kThumbWideBase = 0x02000000;

// ---- C++ twins of guest/micro.s --------------------------------------------------------------------------------

std::uint32_t NativeIntLoop(std::uint32_t n, std::uint32_t*) {
    std::uint32_t a = 1;
    std::uint32_t b = 0x56781234;
    std::uint32_t sum = 0;
    for (; n != 0; --n) {
        a += b;
        b ^= a;
        sum -= a;
        b += n;
        sum += ((a | 0x10) & b) << 3;
        b = std::rotr(b, 7);
    }
    return sum + b;
}

std::uint32_t NativeBranch(std::uint32_t n, std::uint32_t*) {
    std::uint32_t lfsr = 0xACE1;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    for (; n != 0; --n) {
        const bool carry = (lfsr & 1) != 0;
        lfsr >>= 1;
        if (carry) lfsr ^= 0xB400;
        if ((n & 3) == 0) {
            b += 7;
            if ((lfsr & 4) == 0) a += 1;
        } else if (a > b) {
            a -= lfsr >> 12;
            b += 1;
        } else {
            a += 3;
        }
    }
    return a + (b << 8) + lfsr;
}

std::uint32_t NativeMemSeq(std::uint32_t n, std::uint32_t* m) {
    for (std::uint32_t i = 0; i < 4096; ++i)
        m[i] = i * 17;
    std::uint32_t sum = 0;
    for (; n != 0; --n) {
        for (std::uint32_t i = 0; i < 4096; ++i)
            m[4096 + i] = m[i] + n;
        for (std::uint32_t i = 0; i < 4096; ++i)
            sum += m[4096 + i];
    }
    return sum;
}

std::uint32_t NativeMemRand(std::uint32_t n, std::uint32_t* m) {
    for (std::uint32_t i = 0; i < 0x40000; ++i)
        m[i] = i;
    std::uint32_t x = 1;
    std::uint32_t sum = 0;
    for (; n != 0; --n) {
        x = x * 0x19660D + 0x3C6EF35F;
        std::uint32_t& slot = m[x >> 14];
        sum ^= slot;
        slot += sum;
        sum += reinterpret_cast<const std::uint8_t*>(m)[x >> 12];
    }
    return sum;
}

std::uint32_t NativeCall(std::uint32_t n, std::uint32_t*) {
    std::uint32_t r = 0;
    for (; n != 0; --n) {
        r += n;
        const std::uint32_t saved = r + 1;
        r = (r ^ (n << 2)) + saved - n;
        // framed() leaves r1 = n.
        r = (n & 1) == 0 ? r + n : r ^ (n << 2);
    }
    return r;
}

// Every program exists for A32 and, named t-*, for Thumb with the same result: time per iteration compares the two.
constexpr Benchmark kBenchmarks[] = {
    {"int_loop", "simple integer loop", k_micro_int_loop, 1000, NativeIntLoop},
    {"t-int_loop", "", t_micro_int_loop, 1000, NativeIntLoop},
    {"branch", "conditional branches, half unpredictable", k_micro_branch, 5000, NativeBranch},
    {"t-branch", "", t_micro_branch, 5000, NativeBranch},
    {"mem_seq", "sequential load/store", k_micro_mem_seq, 3, NativeMemSeq},
    {"t-mem_seq", "", t_micro_mem_seq, 3, NativeMemSeq},
    {"mem_rand", "random load/store in 1 MiB", k_micro_mem_rand, 5000, NativeMemRand},
    {"t-mem_rand", "", t_micro_mem_rand, 5000, NativeMemRand},
    {"call", "direct, framed and indirect calls", k_micro_call, 1000, NativeCall},
    {"t-call", "", t_micro_call, 1000, NativeCall},
    {"fib", "recursion", k_mixed_fib, 3, native::mixed_fib},
    {"t-fib", "", t_mixed_fib, 3, native::mixed_fib},
    {"crc32", "table lookup", k_mixed_crc32, 3, native::mixed_crc32},
    {"t-crc32", "", t_mixed_crc32, 3, native::mixed_crc32},
    {"sort", "quicksort", k_mixed_sort, 3, native::mixed_sort},
    {"t-sort", "", t_mixed_sort, 3, native::mixed_sort},
    {"matmul", "integer matrix product", k_mixed_matmul, 2, native::mixed_matmul},
    {"t-matmul", "", t_mixed_matmul, 2, native::mixed_matmul},
    {"sha1", "hash block function", k_mixed_sha1, 20, native::mixed_sha1},
    {"t-sha1", "", t_mixed_sha1, 20, native::mixed_sha1},
    {"switch", "byte-code loop with jump table", k_mixed_switch, 5000, native::mixed_switch},
    {"t-switch", "", t_mixed_switch, 5000, native::mixed_switch},
    {"mixed", "all of the compiled programs above", k_mixed_all, 2, native::mixed_all},
    {"t-mixed", "", t_mixed_all, 2, native::mixed_all},
    {"game", "compiled game frame, 2.5k instructions", k_game_frames, 3, native::game_frames},
    {"t-game", "", t_game_frames, 3, native::game_frames},
    {"game-wide", "entity updates of 16 copies of the game, 40k instructions", kWideBase, 2, nullptr},
    {"t-game-wide", "", kThumbWideBase, 2, nullptr},
    {"footprint", "2048 distinct functions, 35k instructions", kFootprintBase, 2, nullptr},
    {"t-footprint", "", kThumbFootprintBase | 1, 2, nullptr},
    {"footprint-s", "128 distinct functions, 2k instructions", kSmallFootprintBase, 20, nullptr},
    {"t-footprint-s", "", kThumbSmallFootprintBase | 1, 20, nullptr},
    {"footprint-r", "footprint with every function 16 times in a row", kRepeatedFootprintBase, 3, nullptr},
    {"t-footprint-r", "", kThumbRepeatedFootprintBase | 1, 3, nullptr},
    {"it", "short conditional sequences without branches", k_micro_it, 1000, nullptr},
    {"t-it", "", t_micro_it, 1000, nullptr},
    {"interwork", "calls into the other instruction set", k_micro_interwork, 1000, nullptr},
    {"t-interwork", "", t_micro_interwork, 1000, nullptr},
    {"f32_chain", "dependent single-precision arithmetic", k_vfp_chain32, 20, native::vfp_chain32},
    {"t-f32_chain", "", t_vfp_chain32, 20, native::vfp_chain32},
    {"f64_chain", "the same in double precision", k_vfp_chain64, 20, native::vfp_chain64},
    {"t-f64_chain", "", t_vfp_chain64, 20, native::vfp_chain64},
    {"f32_arrays", "blend of two arrays", k_vfp_arrays, 10, native::vfp_arrays},
    {"t-f32_arrays", "", t_vfp_arrays, 10, native::vfp_arrays},
    {"f32_matrix", "bone matrices and transformed points", k_vfp_matrix, 10, native::vfp_matrix},
    {"t-f32_matrix", "", t_vfp_matrix, 10, native::vfp_matrix},
    {"f32_vector", "cross products and normalisation", k_vfp_vector, 20, native::vfp_vector},
    {"t-f32_vector", "", t_vfp_vector, 20, native::vfp_vector},
    {"f32_compare", "distances against limits", k_vfp_compare, 10, native::vfp_compare},
    {"t-f32_compare", "", t_vfp_compare, 10, native::vfp_compare},
    {"particles", "structures with integers, floats and doubles", k_vfp_particles, 10, native::vfp_particles},
    {"t-particles", "", t_vfp_particles, 10, native::vfp_particles},
    {"vfp", "the last five together", k_vfp_all, 2, native::vfp_all},
    {"t-vfp", "", t_vfp_all, 2, native::vfp_all},
    {"neon-int", "four lanes of integer multiply-add and mixing", k_neon_int, 16, native::neon_int},
    {"t-neon-int", "", t_neon_int, 16, native::neon_int},
    {"neon-f32", "scale and translate points, accumulate", k_neon_f32, 16, native::neon_f32},
    {"t-neon-f32", "", t_neon_f32, 16, native::neon_f32},
    {"neon-pairs", "interleaved coordinates", k_neon_pairs, 16, native::neon_pairs},
    {"t-neon-pairs", "", t_neon_pairs, 16, native::neon_pairs},
    {"neon", "all three vector workloads", k_neon_all, 8, native::neon_all},
    {"t-neon", "", t_neon_all, 8, native::neon_all},
    {"exclusive", "uncontended atomic increment", k_exclusive, 100, native::exclusive},
    {"t-exclusive", "", t_exclusive, 100, native::exclusive},
    {"entry-neon", "short integer calls after SIMD", kShortFunction, 100, nullptr, kTickBudget, true},
    {"t-entry-neon", "", kThumbShortFunction | 1, 100, nullptr, kTickBudget, true},
    {"mixed-50k", "mixed in runs of 50000 instructions", k_mixed_all, 2, native::mixed_all, kTickBudget},
    {"t-mixed-50k", "", t_mixed_all, 2, native::mixed_all, kTickBudget},
    {"entry", "embedder calls a function of 15 instructions", kShortFunction, 100, nullptr, kTickBudget, true},
    {"t-entry", "", kThumbShortFunction | 1, 100, nullptr, kTickBudget, true},
    {"entry-vfp", "the same on a Cpu that has run VFP code", kShortFunction, 100, nullptr, kTickBudget, true, true},
    {"t-entry-vfp", "", kThumbShortFunction | 1, 100, nullptr, kTickBudget, true, true},
    {"entry-fz", "the same with flush-to-zero and default NaN", kShortFunction, 100, nullptr, kTickBudget, true, true,
     0x03000000},
    {"t-entry-fz", "", kThumbShortFunction | 1, 100, nullptr, kTickBudget, true, true, 0x03000000},
};

// ---- Guest machine ---------------------------------------------------------------------------------------------

// Straight-line functions with random registers and operations, so few handlers and branches repeat.
// Each function is followed by repeats - 1 copies.
std::vector<std::uint32_t> BuildFootprint(std::uint32_t functions, std::uint32_t repeats = 1) {
    std::vector<std::uint32_t> words;
    const auto branch = [&](std::uint32_t opcode, std::size_t target) {
        words.push_back(
            opcode | ((static_cast<std::uint32_t>(target) - static_cast<std::uint32_t>(words.size()) - 2) & 0xFFFFFF));
    };
    const std::size_t main_size = 4 + std::size_t{functions};
    words.push_back(0xE52DE004);  // push {lr}
    words.push_back(0xE1A0C000);  // mov r12, r0
    for (std::uint32_t i = 0; i < functions; ++i) {
        branch(0xEB000000, main_size + 1 + std::size_t{i} * (kFootprintBody + 1));
    }
    words.push_back(0xE25CC001);  // subs r12, r12, #1
    branch(0x1A000000, 2);
    words.push_back(0xE49DF004);  // pop {pc}
    std::uint32_t seed = 12345;
    const auto random = [&seed](std::uint32_t limit) {
        seed = seed * 1103515245 + 12345;
        return (seed >> 16) % limit;
    };
    for (std::uint32_t i = 0; i < functions; ++i) {
        if (i % repeats != 0) {
            for (std::uint32_t j = 0; j <= kFootprintBody; ++j)
                words.push_back(words[words.size() - kFootprintBody - 1]);
            continue;
        }
        for (std::uint32_t j = 0; j < kFootprintBody; ++j) {
            // r0 and r2-r11 are free; r1 stays the data pointer.
            const auto reg = [&random] {
                const std::uint32_t r = random(11);
                return r == 0 ? 0U : r + 1;
            };
            constexpr std::uint32_t kOps[] = {0xE0800000, 0xE0400000, 0xE0200000, 0xE1800000, 0xE0000000, 0xE1C00000};
            const std::uint32_t operands = (reg() << 12);
            switch (random(8)) {
            case 0:
            case 1:
            case 2: words.push_back(kOps[random(6)] | (reg() << 16) | operands | reg()); break;
            case 3: words.push_back(0xE0800000 | (reg() << 16) | operands | ((1 + random(30)) << 7) | reg()); break;
            case 4: words.push_back(0xE2800000 | (reg() << 16) | operands | random(256)); break;
            case 5: words.push_back(0xE1A00000 | operands | ((1 + random(30)) << 7) | (random(4) << 5) | reg()); break;
            case 6: words.push_back(0xE5910000 | operands | (random(512) * 4)); break;
            default: words.push_back(0xE5810000 | operands | (random(512) * 4)); break;
            }
        }
        words.push_back(0xE12FFF1E);  // bx lr
    }
    return words;
}

// A footprint instruction for Thumb, in 16 bits where a compiler would use them: those set the flags, which nothing reads.
void AppendThumb(std::uint32_t word, std::vector<std::uint16_t>& code) {
    const std::uint32_t rn = (word >> 16) & 15;
    const std::uint32_t rd = (word >> 12) & 15;
    const std::uint32_t rm = word & 15;
    const std::uint32_t amount = (word >> 7) & 31;
    const std::uint32_t type = (word >> 5) & 3;
    const bool low = rn < 8 && rd < 8;
    const auto narrow = [&code](std::uint32_t half) { code.push_back(static_cast<std::uint16_t>(half)); };
    const auto wide = [&](std::uint32_t value) {
        narrow(value >> 16);
        narrow(value & 0xFFFF);
    };
    if ((word & 0x0E000000) == 0x04000000) {  // ldr, str
        const std::uint32_t offset = word & 0xFFF;
        const std::uint32_t load = (word >> 20) & 1;
        if (low && offset < 128) return narrow(0x6000 | load << 11 | offset << 4 | rn << 3 | rd);
        return wide(0xF8C00000 | load << 20 | rn << 16 | rd << 12 | offset);
    }
    if ((word & 0x02000000) != 0) {  // add immediate, one byte
        if (low && rd == rn) return narrow(0x3000 | rd << 8 | (word & 0xFF));
        return wide(0xF1000000 | rn << 16 | rd << 8 | (word & 0xFF));
    }
    const std::uint32_t shift = (amount >> 2) << 12 | (amount & 3) << 6 | type << 4;
    const std::uint32_t registers = rd << 8 | shift | rm;
    switch ((word >> 21) & 15) {
    case 0:
        if (low && rm < 8 && rd == rn) return narrow(0x4000 | rm << 3 | rd);
        return wide(0xEA000000 | rn << 16 | registers);
    case 1:
        if (low && rm < 8 && rd == rn) return narrow(0x4040 | rm << 3 | rd);
        return wide(0xEA800000 | rn << 16 | registers);
    case 2:
        if (low && rm < 8) return narrow(0x1A00 | rm << 6 | rn << 3 | rd);
        return wide(0xEBA00000 | rn << 16 | registers);
    case 4:
        if (low && rm < 8 && amount == 0) return narrow(0x1800 | rm << 6 | rn << 3 | rd);
        return wide(0xEB000000 | rn << 16 | registers);
    case 12:
        if (low && rm < 8 && rd == rn) return narrow(0x4300 | rm << 3 | rd);
        return wide(0xEA400000 | rn << 16 | registers);
    case 13:
        if (rd < 8 && rm < 8 && type != 3) return narrow(type << 11 | amount << 6 | rm << 3 | rd);
        return wide(0xEA4F0000 | registers);
    default:
        if (low && rm < 8 && rd == rn) return narrow(0x4380 | rm << 3 | rd);
        return wide(0xEA200000 | rn << 16 | registers);
    }
}

// The same functions as BuildFootprint.
std::vector<std::uint16_t> BuildThumbFootprint(std::uint32_t functions, std::uint32_t repeats = 1) {
    const std::vector<std::uint32_t> words = BuildFootprint(functions, repeats);
    const std::size_t main_size = 5 + std::size_t{functions};
    std::vector<std::uint16_t> bodies;
    std::vector<std::size_t> starts;
    for (std::uint32_t i = 0; i < functions; ++i) {
        starts.push_back(bodies.size());
        for (std::uint32_t j = 0; j < kFootprintBody; ++j)
            AppendThumb(words[main_size + std::size_t{i} * (kFootprintBody + 1) + j], bodies);
        bodies.push_back(0x4770);  // bx lr
    }
    std::vector<std::uint16_t> code{0xB500, 0x4684};  // push {lr}; mov r12, r0
    const std::size_t total = 2 + std::size_t{functions} * 2 + 5;
    for (std::uint32_t i = 0; i < functions; ++i) {  // bl, forward
        const auto offset = static_cast<std::uint32_t>((total + starts[i] - code.size() - 2) * 2);
        code.push_back(static_cast<std::uint16_t>(0xF000 | ((offset >> 12) & 0x3FF)));
        code.push_back(static_cast<std::uint16_t>(0xF800 | ((offset >> 1) & 0x7FF)));
    }
    code.push_back(0xF1BC);  // subs.w r12, r12, #1
    code.push_back(0x0C01);
    const auto back = static_cast<std::uint32_t>(-static_cast<std::int32_t>(functions * 2 + 2 + 2) * 2);
    code.push_back(static_cast<std::uint16_t>(0xF440 | ((back >> 12) & 0x3F)));  // bne.w
    code.push_back(static_cast<std::uint16_t>(0xA800 | ((back >> 1) & 0x7FF)));
    code.push_back(0xBD00);  // pop {pc}
    code.insert(code.end(), bodies.begin(), bodies.end());
    return code;
}

// The game at kWideBase + 64 KiB * (1 + copy), moved there by hand, and a driver that gives every copy its own world
// and then updates one entity of each in turn: compiled code with a large working set.
// For Thumb the driver stays A32.
std::vector<std::uint32_t> BuildWideGame(bool thumb) {
    constexpr std::uint32_t kWorldSize = 0x8000;
    constexpr std::uint32_t kEntityCount = 96;
    constexpr std::size_t kStride = kCopyStride / 4;
    const std::uint32_t base = thumb ? kThumbWideBase : kWideBase;
    const std::uint32_t original = thumb ? kThumbBase : kGuestBase;
    std::vector<std::uint32_t> words(kStride * (1 + kWideCopies));
    for (std::uint32_t copy = 0; copy < kWideCopies; ++copy) {
        std::uint32_t* const image = words.data() + kStride * (1 + copy);
        const std::uint32_t delta = base + kCopyStride * (1 + copy) - original;
        if (thumb) {
            std::copy(std::begin(kThumbImage), std::end(kThumbImage), image);
        } else {
            std::copy(std::begin(kGuestImage), std::end(kGuestImage), image);
        }
        const auto move = [&](std::uint32_t offset) {
            auto* const place = reinterpret_cast<std::uint8_t*>(image) + offset;
            std::uint32_t word = 0;
            std::memcpy(&word, place, 4);
            if (!thumb && (word & 0x0FF00000) == 0x03400000) {
                const std::uint32_t high = (((word >> 4) & 0xF000) | (word & 0xFFF)) + (delta >> 16);
                word = (word & 0xFFF0F000) | ((high & 0xF000) << 4) | (high & 0xFFF);
            } else if (thumb && (word & 0xFBF0) == 0xF2C0) {  // the first half is the lower one
                const std::uint32_t high =
                    ((word & 15) << 12 | (word >> 10 & 1) << 11 | (word >> 28 & 7) << 8 | (word >> 16 & 0xFF)) +
                    (delta >> 16);
                word = (word & 0x8F00FBF0) | high >> 12 | (high >> 11 & 1) << 10 | (high >> 8 & 7) << 28 |
                       (high & 0xFF) << 16;
            } else {
                word += delta;
            }
            std::memcpy(place, &word, 4);
        };
        if (thumb) {
            std::for_each(std::begin(kThumbGameAbsolute), std::end(kThumbGameAbsolute), move);
        } else {
            std::for_each(std::begin(kGuestGameAbsolute), std::end(kGuestGameAbsolute), move);
        }
    }
    std::uint32_t next = 0;
    const auto emit = [&](std::uint32_t word) { words[next++] = word; };
    const auto calls = [&](std::uint32_t set_argument, std::uint32_t function) {
        for (std::uint32_t copy = 0; copy < kWideCopies; ++copy) {
            emit(set_argument);
            emit(0xE2851000 | (copy * kWorldSize >> 12) | 10 << 8);  // add r1, r5, #(copy * 32 KiB)
            const std::uint32_t target = base + kCopyStride * (1 + copy) + (function - original);
            const std::uint32_t offset = target - (base + 4 * next) - 8;
            emit((thumb ? 0xFA000000 | (offset & 2) << 23 : 0xEB000000) | ((offset >> 2) & 0xFFFFFF));
        }
    };
    emit(0xE92D4070);                  // push {r4, r5, r6, lr}
    emit(0xE1A04000);                  // mov r4, r0
    emit(0xE1A05001);                  // mov r5, r1
    calls(0xE3A00000, thumb ? t_game_frames : k_game_frames);  // mov r0, #0: no frames, only the setup
    const std::uint32_t frame = next;
    emit(0xE3A06000);  // mov r6, #0
    const std::uint32_t entity = next;
    calls(0xE1A00006, thumb ? t_game_entity : k_game_entity);  // mov r0, r6
    const auto branch = [&](std::uint32_t opcode, std::uint32_t target) {
        emit(opcode | ((target - next - 2) & 0xFFFFFF));
    };
    emit(0xE2866001);  // add r6, r6, #1
    emit(0xE3560000 | kEntityCount);
    branch(0x1A000000, entity);
    emit(0xE2544001);  // subs r4, r4, #1
    branch(0x1A000000, frame);
    emit(0xE8BD8070);  // pop {r4, r5, r6, pc}; r0 is the result of the last update
    return words;
}

template <typename CpuType>
class FastArmEngine : public Engine {
public:
    void SetDirectBase(void* base) override { memory_.SetDirectBase(base); }

    bool Map(std::uint32_t base, std::uint8_t* pages, std::size_t size, bool writable) override {
        return memory_.Map(GuestAddress{base}, pages, size,
                           Permission::Read | (writable ? Permission::Write : Permission::Execute));
    }

    void SetFpscr(std::uint32_t value) override { cpu_.Vfp().fpscr = value; }

    void Invalidate(std::uint32_t address, std::size_t size) override {
        cpu_.InvalidateCode(GuestAddress{address}, size);
    }

    Outcome Execute(const Benchmark& benchmark, std::uint32_t iterations, std::uint32_t exit) override {
        CpuState& state = cpu_.State();
        state = {};
        state.regs[0] = iterations;
        state.regs[1] = kDataBase;
        state.regs[13] = kStackTop;
        const bool thumb = (benchmark.entry & 1) != 0;
        const auto enter = [&] {
            state.regs[14] = exit;
            state.regs[15] = benchmark.entry;
            state.cpsr = thumb ? 0x30 : 0x10;
        };
        const auto start = std::chrono::steady_clock::now();
        RunResult result;
        std::uint64_t executed = 0;
        for (std::uint32_t call = benchmark.one_call ? iterations : 1; call != 0; --call) {
            enter();
            do {
                result = cpu_.Run(benchmark.budget);
                executed += result.executed;
            } while (result.reason == StopReason::BudgetExhausted);
            if (result.reason != StopReason::SupervisorCall) break;
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        return {result.reason == StopReason::SupervisorCall && state.regs[13] == kStackTop, state.regs[0], executed,
                elapsed.count()};
    }

protected:
    static SupervisorAction SupervisorCall(Host&, std::span<std::uint32_t, 16> regs, std::uint32_t,
                                           std::uint32_t immediate) {
        if (immediate != 1) return SupervisorAction::Stop;
        ++regs[0];
        return SupervisorAction::Continue;
    }

    AddressSpace memory_;
    Host host_;
    CpuType& cpu_;

    explicit FastArmEngine(CpuType& cpu) : cpu_(cpu) {}
};

class FastArm final : public FastArmEngine<Cpu> {
public:
    FastArm(Backend backend, bool svc)
        : FastArmEngine(cpu),
          cpu(memory_, svc ? &host_ : nullptr, {.backend = backend, .register_svc = svc ? SupervisorCall : nullptr}) {}

private:
    Cpu cpu;
};

struct JitTotals {
    std::uint64_t instructions = 0;
    std::uint64_t bytes = 0;
};

#if FASTARM_BENCH_JIT
class JitEngine final : public FastArmEngine<JitCpu> {
public:
    explicit JitEngine(JitTotals& totals, bool svc = false)
        : FastArmEngine(cpu), totals_(totals), cpu(cache_, svc ? &host_ : nullptr, svc ? SupervisorCall : nullptr) {}

    ~JitEngine() override {
        totals_.instructions += cpu.Stats().translated_instructions;
        totals_.bytes += cpu.Stats().translated_bytes;
    }

private:
    JitTotals& totals_;
    std::unique_ptr<CodeMemory> code_ = AllocateCode(64U << 20);
    JitCache cache_{memory_, *code_};
    JitCpu cpu;
};
#endif

class Machine {
public:
    explicit Machine(Backend backend, bool svc = false) : Machine(std::make_unique<FastArm>(backend, svc)) {}

    explicit Machine(std::unique_ptr<Engine> engine)
        : data_(arena_.Allocate(GuestAddress{kDataBase}, kDataSize)), engine_(std::move(engine)) {
        engine_->SetDirectBase(arena_.Base());
        ok_ = engine_->Map(kDataBase, data_, kDataSize, true);
        AddCode(kGuestBase, std::vector(std::begin(kGuestImage), std::end(kGuestImage)));
        AddCode(kFootprintBase, BuildFootprint(kFootprintFunctions));
        AddCode(kSmallFootprintBase, BuildFootprint(kSmallFootprintFunctions));
        AddCode(kRepeatedFootprintBase, BuildFootprint(kFootprintFunctions, kRepeats));
        AddCode(kWideBase, BuildWideGame(false));
        AddCode(kThumbBase, std::vector(std::begin(kThumbImage), std::end(kThumbImage)));
        AddCode(kThumbFootprintBase, BuildThumbFootprint(kFootprintFunctions));
        AddCode(kThumbSmallFootprintBase, BuildThumbFootprint(kSmallFootprintFunctions));
        AddCode(kThumbRepeatedFootprintBase, BuildThumbFootprint(kFootprintFunctions, kRepeats));
        AddCode(kThumbWideBase, BuildWideGame(true));
        std::vector<std::uint16_t> function;
        for (std::uint32_t i = 0; i < kFootprintBody; ++i)
            AppendThumb(BuildFootprint(kSmallFootprintFunctions)[(kShortFunction - kSmallFootprintBase) / 4 + i],
                        function);
        function.push_back(0x4770);
        AddCode(kThumbShortFunction, function);
        AddCode(kSvcBase, std::vector<std::uint32_t>{
                              0xE1A02000,  // mov r2, r0
                              0xE3A00000,  // mov r0, #0
                              0xEF000001,  // svc #1: increment r0
                              0xE2522001,  // subs r2, r2, #1
                              0x1AFFFFFC,  // bne back to svc
                              0xE12FFF1E,  // bx lr
                          });
    }

    // Gives the Cpu the history that the benchmark asks for.
    void Prepare(const Benchmark& benchmark) {
        if (std::string(benchmark.name).ends_with("entry-neon")) {
            ok_ = ok_ && Execute({"", "", k_neon_all, 1, nullptr}, 1).ok;
            ClearData();
            return;
        }
        if (!benchmark.after_vfp) return;
        for (const std::uint32_t entry : {std::uint32_t{k_vfp_all}, std::uint32_t{t_vfp_all}})
            ok_ = ok_ && Execute({"", "", entry, 1, nullptr}, 1).ok;
        engine_->SetFpscr(benchmark.fpscr);
        ClearData();
    }

    void ClearData() { std::memset(data_, 0, kDataSize); }

    Outcome Execute(const Benchmark& benchmark, std::uint32_t iterations) {
        const std::uint32_t exit = (benchmark.entry & 1) ? kThumbBase | 1 : kGuestBase;  // svc #0
        if (!ok_) return {};
        return engine_->Execute(benchmark, iterations, exit);
    }

    void Invalidate(std::uint32_t address, std::size_t size) { engine_->Invalidate(address, size); }

private:
    template <typename Unit>
    void AddCode(std::uint32_t base, const std::vector<Unit>& code) {
        const std::size_t size = (code.size() * sizeof(Unit) + 0x3FFF) & ~std::size_t{0x3FFF};
        auto* pages = arena_.Allocate(GuestAddress{base}, size);
        std::memcpy(pages, code.data(), code.size() * sizeof(Unit));
        ok_ = ok_ && engine_->Map(base, pages, size, false);
    }

    PageArena arena_;
    std::uint8_t* data_;
    std::unique_ptr<Engine> engine_;
    bool ok_ = false;
};

// GHz from a chain of dependent one-cycle additions.
double MeasureClock() {
    double best = 0;
#if defined(__aarch64__)
    for (int round = 0; round < 8; ++round) {
        constexpr std::uint64_t kIterations = 4'000'000;
        std::uint64_t count = kIterations;
        std::uint64_t x = 0;
        const auto start = std::chrono::steady_clock::now();
        __asm__ volatile("1:\n"
                         ".rept 16\n add %1, %1, #1\n .endr\n"
                         "subs %0, %0, #1\n b.ne 1b\n"
                         : "+r"(count), "+r"(x)
                         :
                         : "cc");
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        best = std::max(best, static_cast<double>(kIterations) * 16 / elapsed.count() / 1e9);
    }
#endif
    return best;
}

template <typename... Arguments>
std::string Format(const char* format, Arguments... arguments) {
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer), format, arguments...);
    return buffer;
}

// `filter`: part of a name, or exact names separated by commas (a trailing comma selects a single one).
bool Selected(const std::string& name, const std::string& filter) {
    if (filter.find(',') == std::string::npos) return name.find(filter) != std::string::npos;
    return ("," + filter + ",").find("," + name + ",") != std::string::npos;
}

double Median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

#if FASTARM_BENCH_DYNARMIC || FASTARM_BENCH_JIT
// Replay the default backend's calibration as well: some programs carry data from one run to the next.
double Replay(std::unique_ptr<Engine> engine, const Benchmark& benchmark, const Outcome& reference,
              std::uint32_t calibrated, std::uint32_t iterations, const std::vector<Outcome>& expected,
              bool check_count, bool& ok) {
    Machine machine(std::move(engine));
    machine.Prepare(benchmark);
    std::uint32_t n = benchmark.check_iterations;
    Outcome outcome = machine.Execute(benchmark, n);
    if (outcome.unsupported) return 0;
    if (!outcome.ok || outcome.value != reference.value ||
        (check_count && outcome.instructions != reference.instructions)) {
        ok = false;
        return 0;
    }
    while (n < calibrated) {
        n *= 2;
        outcome = machine.Execute(benchmark, n);
        if (outcome.unsupported) return 0;
        if (!outcome.ok) {
            ok = false;
            return 0;
        }
    }
    std::vector<double> times;
    for (const Outcome& run : expected) {
        outcome = machine.Execute(benchmark, iterations);
        if (outcome.unsupported) return 0;
        ok = ok && outcome.ok && outcome.value == run.value &&
             (!check_count || outcome.instructions == run.instructions);
        times.push_back(outcome.seconds);
    }
    return Median(times);
}
#endif

#if FASTARM_BENCH_JIT
// One copy of the executable image and jump table, disjoint worlds and stacks.
// Time complete batches against a common wall clock. The maintenance CPU contributes no instructions.
bool RunShared(const Options& options, Machine& oracle, const std::function<void(const std::string&)>& print) {
    const bool shared = Selected("shared", options.filter);
    const bool invalidate = Selected("shared-invalidate", options.filter);
    if (!shared && !invalidate) return true;
    using Clock = std::chrono::steady_clock;
    constexpr unsigned frames = 4;
    constexpr Benchmark wide{"game-wide", "", kWideBase, frames, nullptr};
    oracle.ClearData();
    const auto expected = oracle.Execute(wide, frames);
    if (!expected.ok) return false;
    const auto words = BuildWideGame(false);
    const auto bytes = words.size() * 4;
    PageArena arena;
    auto* image = arena.Allocate(GuestAddress{kWideBase}, bytes);
    std::memcpy(image, words.data(), bytes);
    auto* data = arena.Allocate(GuestAddress{kDataBase}, 5 * kDataSize);
    AddressSpace memory;
    memory.SetDirectBase(arena.Base());
    if (!memory.Map(GuestAddress{kWideBase}, image, bytes, Permission::Read | Permission::Execute) ||
        !memory.Map(GuestAddress{kDataBase}, data, 5 * kDataSize, Permission::Read | Permission::Write))
        return false;
    auto code = AllocateCode(64U << 20);
    JitCache cache(memory, *code);
    constexpr auto copy = kWideBase + kCopyStride;
    constexpr auto entity = copy + k_game_entity - kGuestBase;
    constexpr auto entity_words = 41;  // through pop {r4-r6, pc} in the A32 guest image
    static_assert(kGuestImage[(k_game_entity - kGuestBase) / 4 + entity_words - 1] == 0xE8BD8070);
    const auto execute = [&](JitCpu& cpu, unsigned n, std::uint32_t pc, unsigned arg) {
        auto& state = cpu.State();
        state = {};
        const auto base = kDataBase + n * kDataSize;
        state.regs[0] = arg;
        state.regs[1] = base;
        state.regs[13] = base + kDataSize;
        state.regs[14] = copy;  // svc #0
        state.regs[15] = pc;
        const auto result = cpu.Run(100'000'000);
        return result.reason == StopReason::SupervisorCall && state.regs[13] == base + kDataSize &&
               (pc != kWideBase || (state.regs[0] == expected.value && result.executed == expected.instructions));
    };
    JitCpu maintenance(cache);
    if (!execute(maintenance, 4, copy + k_game_frames - kGuestBase, 0) || !execute(maintenance, 4, entity, 1))
        return false;
    std::atomic<bool> ok{true};
    const auto measure = [&](unsigned count, bool rewrite) {
        std::vector<double> samples;
        for (int repeat = 0; repeat < options.repeats; ++repeat) {
            Clock::time_point start;
            std::barrier ready(count + 1, [&]() noexcept { start = Clock::now(); });
            std::array<std::uint64_t, 4> batches{};
            std::array<Clock::time_point, 4> ends;
            std::vector<std::thread> workers;
            const auto duration = std::chrono::duration<double>(options.seconds);
            for (unsigned i = 0; i < count; ++i) {
                workers.emplace_back([&, i] {
                    JitCpu cpu(cache);
                    if (!execute(cpu, i, kWideBase, frames)) ok = false;
                    ready.arrive_and_wait();
                    std::uint64_t completed = 0;
                    Clock::time_point end;
                    do {
                        if (!execute(cpu, i, kWideBase, frames)) {
                            ok = false;
                            break;
                        }
                        ++completed;
                        end = Clock::now();
                    } while (end - start < duration);
                    batches[i] = completed;
                    ends[i] = end;
                });
            }
            ready.arrive_and_wait();
            if (rewrite) {
                const auto period = std::chrono::milliseconds(1);
                for (auto tick = start + period; tick - start < duration; tick += period) {
                    std::this_thread::sleep_until(tick);
                    cache.InvalidateCode(GuestAddress{entity}, entity_words * 4);
                    if (!execute(maintenance, 4, entity, 1)) ok = false;
                }
            }
            for (auto& worker : workers)
                worker.join();
            const std::chrono::duration<double> elapsed = *std::max_element(ends.begin(), ends.begin() + count) - start;
            const auto total = std::accumulate(batches.begin(), batches.end(), std::uint64_t{0});
            samples.push_back(total * expected.instructions / elapsed.count() / 1e6);
        }
        return Median(samples);
    };
    const double one = shared ? measure(1, false) : 0;
    const double four = measure(4, false);
    if (shared)
        print(Format("shared             1 thread %.1f MIPS   4 threads %.1f MIPS   %.2fx", one, four, four / one));
    if (invalidate) {
        const double concurrent = measure(4, true);
        print(Format("shared-invalidate  4 threads %.1f -> %.1f MIPS   drop %.2f%%", four, concurrent,
                     100 * (1 - concurrent / four)));
    }
    return ok.load();
}
#endif

constexpr Benchmark kLatency[] = {
    {"translate", "ns/guest instruction", kFootprintBase, 1, nullptr},
    {"svc", "ns/round trip", kSvcBase, 10000, nullptr},
    {"invalidate", "ns/invalidation", kSmallFootprintBase, 1, nullptr},
};

// Each round runs the same group once. Only the invalidating pass pays for dropping and rebuilding code.
Outcome RunGroup(Machine& machine, const Benchmark& benchmark, bool invalidate) {
    constexpr std::uint32_t kRounds = 4 * kSmallFootprintFunctions;
    machine.ClearData();
    std::uint32_t checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::uint32_t i = 0; i < kRounds; ++i) {
        if (invalidate) {
            const std::uint32_t function = i % kSmallFootprintFunctions;
            machine.Invalidate(kShortFunction + function * (kFootprintBody + 1) * 4, 8);
        }
        const Outcome outcome = machine.Execute(benchmark, 1);
        if (!outcome.ok) return outcome;
        checksum = checksum * 31 + outcome.value;
    }
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    return {true, checksum, 0, elapsed.count() / kRounds};
}

template <typename Create>
double MeasureLatency(const Benchmark& benchmark, const Options& options, const Outcome& reference,
                      std::uint32_t iterations, Create create, bool& ok) {
    std::vector<double> times;
    if (benchmark.entry == kFootprintBase) {
        for (int i = 0; i < options.repeats; ++i) {
            Machine machine(create());
            const Outcome cold = machine.Execute(benchmark, 1);
            machine.ClearData();
            const Outcome hot = machine.Execute(benchmark, 1);
            ok = ok && cold.ok && hot.ok && cold.value == reference.value && hot.value == reference.value;
            times.push_back((cold.seconds - hot.seconds) * 1e9 / reference.instructions);
        }
    } else {
        Machine machine(create());
        const Outcome warm = machine.Execute(benchmark, benchmark.check_iterations);
        ok = ok && warm.ok;
        for (int i = 0; i < options.repeats; ++i) {
            if (benchmark.entry == kSvcBase) {
                const Outcome run = machine.Execute(benchmark, iterations);
                ok = ok && run.ok && run.value == iterations;
                times.push_back(run.seconds * 1e9 / iterations);
            } else {
                const Outcome hot = RunGroup(machine, benchmark, false);
                const Outcome changed = RunGroup(machine, benchmark, true);
                ok = ok && hot.ok && changed.ok && hot.value == reference.value && changed.value == reference.value;
                times.push_back((changed.seconds - hot.seconds) * 1e9);
            }
        }
    }
    return Median(times);
}

bool RunLatency(const Options& options, [[maybe_unused]] JitTotals& totals,
                const std::function<void(const std::string&)>& print) {
    bool first = true;
    bool all_ok = true;
    for (const Benchmark& benchmark : kLatency) {
        if (!Selected(benchmark.name, options.filter)) continue;
        if (first) {
            std::string header = Format("%-14s %12s", "latency", BackendName(DefaultBackend()));
#if FASTARM_BENCH_DYNARMIC
            header += "     Dynarmic  FastArm/Dynarmic";
#endif
#if FASTARM_BENCH_JIT
            header += "          JIT";
#if FASTARM_BENCH_DYNARMIC
            header += "  JIT/Dynarmic";
#endif
#endif
            print(header + "  unit");
            first = false;
        }
        const bool svc = benchmark.entry == kSvcBase;
        Machine oracle(Backend::Reference, svc);
        const Outcome reference = benchmark.entry == kSmallFootprintBase
                                      ? RunGroup(oracle, benchmark, false)
                                      : oracle.Execute(benchmark, benchmark.check_iterations);
        bool ok = reference.ok && (!svc || reference.value == benchmark.check_iterations);
        std::uint32_t iterations = benchmark.check_iterations;
        if (svc) {
            Machine calibration(DefaultBackend(), true);
            const Outcome sample = calibration.Execute(benchmark, iterations);
            ok = ok && sample.ok && sample.value == iterations;
            iterations =
                static_cast<std::uint32_t>(std::clamp(iterations * options.seconds / sample.seconds, 1.0, 4e9));
        }
        const double time = MeasureLatency(
            benchmark, options, reference, iterations,
            [svc] { return std::make_unique<FastArm>(DefaultBackend(), svc); }, ok);
        std::string line = Format("%-14s %12.1f", benchmark.name, time);
#if FASTARM_BENCH_DYNARMIC
        bool dyn_ok = true;
        const double dyn = MeasureLatency(benchmark, options, reference, iterations, CreateDynarmic, dyn_ok);
        line += Format(" %12.1f %17.2f", dyn, time / dyn);
        ok = ok && dyn_ok;
#endif
#if FASTARM_BENCH_JIT
        const double jit = MeasureLatency(
            benchmark, options, reference, iterations, [&] { return std::make_unique<JitEngine>(totals, svc); }, ok);
        line += Format(" %12.1f", jit);
#if FASTARM_BENCH_DYNARMIC
        line += Format(" %13.2f", jit / dyn);
#endif
#endif
        line += Format("  %s", benchmark.kind);
        if (!ok) line += "  WRONG RESULT";
        print(line);
        all_ok = all_ok && ok;
    }
    return all_ok;
}

}  // namespace

Options ParseOptions(int argc, const char* const* argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--quick") {
            options.compare_backends = false;
        } else if (argument == "--seconds" && i + 1 < argc) {
            options.seconds = std::max(0.01, std::atof(argv[++i]));
        } else if (argument == "--repeats" && i + 1 < argc) {
            options.repeats = std::max(1, std::atoi(argv[++i]));
        } else if (!argument.starts_with("-")) {
            options.filter = argument;
        }
    }
    return options;
}

bool Run(const Options& options, const std::function<void(const std::string&)>& print) {
    std::vector<Backend> backends{DefaultBackend()};
    if (options.compare_backends) {
        for (const Backend backend : {Backend::TailCall, Backend::ComputedGoto, Backend::Reference}) {
            if (IsBackendAvailable(backend)) backends.push_back(backend);
        }
    }
    bool all_ok = true;
    Machine oracle(Backend::Reference);
    const PageBuffer native_memory = AllocatePages(kDataSize);
    auto* const native_words = reinterpret_cast<std::uint32_t*>(native_memory.get());

    print(Format("host clock %.2f GHz; median of %d runs of %.2f s; MIPS = retired guest instructions / us",
                 MeasureClock(), options.repeats, options.seconds));
    std::string header = Format("%-14s", "benchmark");
    for (const Backend backend : backends)
        header += Format(" %10s", BackendName(backend));
    header += "   best  cyc/insn  x native   ns/iteration";
#if FASTARM_BENCH_DYNARMIC
    header += "  FastArm/Dynarmic";
#endif
#if FASTARM_BENCH_JIT
    header += "        JIT";
#if FASTARM_BENCH_DYNARMIC
    header += "  JIT/Dynarmic";
#endif
#endif
    JitTotals totals;
    bool print_header = true;
    double arm_time = 0;  // per iteration of the last A32 program, which is called `arm_name`
    std::string arm_name;

    for (const Benchmark& benchmark : kBenchmarks) {
        if (!Selected(benchmark.name, options.filter)) continue;
        if (print_header) {
            print(header + "  speed vs a32");
            print_header = false;
        }
        std::string line = Format("%-14s", benchmark.name);
        std::string details;
        bool first = true;
        for (const Backend backend : backends) {
            Machine machine(backend);
            machine.Prepare(benchmark);
            // Correctness at a small size, against the oracle of this benchmark.
            const std::uint32_t check = benchmark.check_iterations;
            oracle.ClearData();
            const Outcome reference = oracle.Execute(benchmark, check);
            const Outcome checked = machine.Execute(benchmark, check);
            bool ok = checked.ok && reference.ok && checked.value == reference.value &&
                      checked.instructions == reference.instructions;
            if (benchmark.native != nullptr) ok = ok && checked.value == benchmark.native(check, native_words);

            // Calibrate, then time.
            std::uint32_t iterations = check;
            Outcome outcome = checked;
            while (outcome.seconds < options.seconds / 8 && iterations < (1U << 30)) {
                iterations *= 2;
                outcome = machine.Execute(benchmark, iterations);
            }
#if FASTARM_BENCH_DYNARMIC || FASTARM_BENCH_JIT
            const std::uint32_t calibrated = iterations;
            std::vector<Outcome> timed;
#endif
            iterations =
                static_cast<std::uint32_t>(std::clamp(iterations * options.seconds / outcome.seconds, 1.0, 4e9));
            std::vector<double> rates;
            for (int i = 0; i < options.repeats; ++i) {
                outcome = machine.Execute(benchmark, iterations);
                ok = ok && outcome.ok;
#if FASTARM_BENCH_DYNARMIC || FASTARM_BENCH_JIT
                if (first) timed.push_back(outcome);
#endif
                rates.push_back(static_cast<double>(outcome.instructions) / outcome.seconds / 1e6);
            }
            const double median = Median(rates);
            line += Format(" %10.1f", median);
            if (first) {
                const double clock = MeasureClock();
                double ratio = 0;
                if (benchmark.native != nullptr) {
                    const auto start = std::chrono::steady_clock::now();
                    const std::uint32_t expected = benchmark.native(iterations, native_words);
                    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
                    ok = ok && expected == outcome.value;
                    ratio = static_cast<double>(outcome.instructions) / median / 1e6 / elapsed.count();
                }
                const double time =
                    static_cast<double>(outcome.instructions) / median * 1000 / static_cast<double>(iterations);
                details = Format(" %6.0f  %8.2f  %8.1f  %13.1f", *std::max_element(rates.begin(), rates.end()),
                                 clock * 1000 / median, ratio, time);
#if FASTARM_BENCH_DYNARMIC
                bool dyn_ok = true;
                const double dyn =
                    Replay(CreateDynarmic(), benchmark, reference, calibrated, iterations, timed, false, dyn_ok);
                std::vector<double> fast_times;
                for (const auto& run : timed)
                    fast_times.push_back(run.seconds);
                details += dyn ? Format(" %17.2f", Median(fast_times) / dyn) : Format(" %17s", "-");
                if (!dyn_ok) {
                    all_ok = false;
                    details += "  WRONG RESULT (Dynarmic)";
                }
#endif
#if FASTARM_BENCH_JIT
                bool jit_ok = true;
                const double jit = Replay(std::make_unique<JitEngine>(totals), benchmark, reference, calibrated,
                                          iterations, timed, true, jit_ok);
                details += Format(" %10.1f", jit ? outcome.instructions / jit / 1e6 : 0);
#if FASTARM_BENCH_DYNARMIC
                details += dyn ? Format(" %13.2f", jit / dyn) : Format(" %13s", "-");
#endif
                if (!jit_ok || !jit) {
                    all_ok = false;
                    details += "  WRONG RESULT (JIT)";
                }
#endif
                const std::string name = benchmark.name;
                if (!name.starts_with("t-")) {
                    arm_time = time;
                    arm_name = name;
                } else if (name.substr(2) == arm_name) {
                    details += Format("  %11.0f%%", arm_time / time * 100);
                }
                first = false;
            }
            if (!ok) {
                all_ok = false;
                details += Format("  WRONG RESULT (%s)", BackendName(backend));
            }
        }
        print(line + details);
    }
    if (!RunLatency(options, totals, print)) all_ok = false;
#if FASTARM_BENCH_JIT
    if (!RunShared(options, oracle, print)) all_ok = false;
    if (totals.instructions)
        print(Format("JIT %.2f bytes/guest instruction", double(totals.bytes) / totals.instructions));
#endif
    print(all_ok ? "results verified" : "RESULTS WRONG");
    return all_ok;
}

}  // namespace fastarm::bench
