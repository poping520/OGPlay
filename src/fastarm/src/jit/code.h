#pragma once

#include "context.h"
#include "trace.h"

#include <vector>

namespace fastarm::jit {

// The indirect stub uses the same fold and field width. Keep the interpreter's table independent.
inline constexpr unsigned kJumpBits = 16;
inline constexpr unsigned kJumpCount = 1U << kJumpBits;

constexpr std::uint32_t JumpIndex(std::uint32_t pc) {
    return ((pc ^ (pc >> FA_JUMP_CACHE_FOLD)) >> 1) & (kJumpCount - 1);
}

// All offsets are in bytes from the execution base. A BL identifies its site by the address just after it.
// SlowNext continues at the next BL's metadata if the reference step falls through.
enum class Exit { Budget, Link, Slow, SlowNext, Guard };

struct Site {
    Exit exit;
    std::uint32_t offset;
    std::uint32_t resume;  // guest pc for Budget/Link, code offset for Slow (0: redispatch), unused for Guard
    std::uint32_t refund;
    Instruction instruction{};
    FlagRecipe recipe{};
};

struct Block {
    std::vector<std::uint32_t> words;
    std::vector<Site> sites;
};

struct Stubs {
    std::uint32_t leave;
    std::uint32_t indirect;
    std::uint32_t vfp, neon, check_neon;
    std::uint32_t vmrs, vmsr;
    std::uint32_t ldrex, strex;
};

// Returns the execution address after a BL, or zero on an indirect miss (target in regs[15]).
using Enter = const std::uint32_t* (*)(Context*, const std::uint32_t*, const std::uint32_t*, const void*);
std::vector<FlagRecipe> Analyze(Trace& trace);
Stubs EmitStubs(std::vector<std::uint32_t>& words);
Block Emit(const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start);
std::uint32_t DirectBranch(std::int32_t distance);

}  // namespace fastarm::jit
