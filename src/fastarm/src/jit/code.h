#pragma once

#include "context.h"
#include "trace.h"

#include <vector>

namespace fastarm::jit {

// All offsets are in bytes from the execution base. A BL identifies its site by the address just after it.
// SlowNext continues at the next BL's metadata if the reference step falls through.
enum class Exit { Budget, Link, Slow, SlowNext, Guard };

struct Site {
    Exit exit;
    std::uint32_t offset;
    std::uint32_t resume;  // guest pc for Budget/Link, code offset for Slow, unused for Guard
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
};

// Returns the execution address after a BL, or zero on an indirect miss (target in regs[15]).
using Enter = const std::uint32_t* (*)(Context*, const std::uint32_t*, const std::uint32_t*, const void*);
Stubs EmitStubs(std::vector<std::uint32_t>& words);
Block Emit(const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start);
std::uint32_t DirectBranch(std::int32_t distance);

}  // namespace fastarm::jit
