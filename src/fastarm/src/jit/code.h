#pragma once

#include "architecture.h"
#include "context.h"
#include "trace.h"

#include <vector>

namespace fastarm::jit {

// Generated indirect jumps use the same fold and field width. Keep the interpreter's table independent.
inline constexpr unsigned kJumpBits = 16;
inline constexpr unsigned kJumpCount = 1U << kJumpBits;

constexpr std::uint32_t JumpIndex(std::uint32_t pc) {
    return ((pc ^ (pc >> FA_JUMP_CACHE_FOLD)) >> 1) & (kJumpCount - 1);
}

// All offsets are in bytes from the execution base. The host maps return addresses to site indices.
// SlowNext continues at the next site's metadata if the reference step falls through.
enum class Exit { Budget, Link, Slow, SlowNext, Guard, Retry };

struct Site {
    Exit exit;
    std::uint32_t offset;
    std::uint32_t resume;  // guest pc for Budget/Link, code offset for Slow (0: redispatch), trace PC for Retry
    std::uint32_t refund;
    Instruction instruction{};
    FlagRecipe recipe{};
    std::uint32_t patch = 0;  // separate hot displacement, or zero for an in-place branch

    std::uint32_t PatchOffset() const { return patch ? patch : offset; }
};

// Scratch output, overwritten by every Emit. Its owner reuses the storage.
struct Block {
    bool group_transfers = true;
    CodeBuffer code;
    std::vector<Site> sites;
};

// Returns a site address (arm64: following the exit call), or zero on an indirect miss (target in regs[15]).
using Enter = const std::byte* (*)(Context*, const std::byte*, const std::byte*, const void*);
void Analyze(Trace& trace, std::vector<FlagRecipe>& recipes);
Stubs EmitStubs(CodeBuffer& code);
void Emit(Block& block, const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start);

}  // namespace fastarm::jit
