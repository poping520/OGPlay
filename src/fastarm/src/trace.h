#pragma once

#include "fastarm/address_space.h"
#include "decode.h"

#include <array>
#include <cstdint>

namespace fastarm {

// Upper bound of guest instructions in one trace, and so of the budget overshoot.
inline constexpr std::uint32_t kMaxTraceInstructions = 64;

enum FlagMask : std::uint8_t { kFlagNZ = 1, kFlagC = 2, kFlagV = 4, kFlagAll = 7 };

// How the trace proceeds after an instruction.
enum class Flow : std::uint8_t {
    Next,
    Follow,       // direct jump to `target`, continue there
    Leave,        // direct jump to `target`, trace ends
    SideExit,     // conditional jump to `target`, trace continues with the next instruction
    Return,       // indirect jump predicted to go to `target`, continue there under a guard
    KnownReturn,  // same, but the target is proven
    Indirect,     // indirect jump; ends the trace unless conditional
};

struct Instruction : Decoded {
    std::uint32_t raw = 0;
    std::uint32_t target = 0;
    Flow flow = Flow::Next;
    std::uint8_t it_state = 0;           // its own ITSTATE
    std::uint8_t live_flags = kFlagAll;  // flags the host has to hold after this instruction
    std::uint8_t stale_flags = 0;        // flags the host does not hold where it may stop here; a recipe has them
    bool dead_link = false;              // a call whose return address is overwritten before anything can see it
};

struct Trace {
    Instruction instructions[kMaxTraceInstructions];
    std::uint32_t count = 0;
    bool fall_through = false;
    std::uint32_t resume_pc = 0;
};

constexpr std::uint8_t ConditionReads(unsigned condition) {
    switch (condition >> 1) {
    case 0:
    case 2: return kFlagNZ;
    case 1: return kFlagC;
    case 3: return kFlagV;
    case 4: return kFlagNZ | kFlagC;
    case 5:
    case 6: return kFlagNZ | kFlagV;
    default: return 0;
    }
}

// Accesses memory, so it may fault or run a hook that ends the trace.
constexpr bool IsTransfer(Class cls) {
    return cls == Class::Single || cls == Class::SingleExtra || cls == Class::Dual || cls == Class::Multiple ||
           cls == Class::TableBranch || cls == Class::VfpSingle || cls == Class::VfpMultiple;
}

// Flags an instruction writes if its condition passes. The carry of a shift by register is missing: the amount decides.
inline std::uint8_t FlagWrites(const Decoded& insn) {
    if (insn.cls == Class::Multiply) return Bit(insn.word, 20) ? kFlagNZ : 0;
    if (insn.cls == Class::VfpFlags) return kFlagAll;
    if (insn.cls != Class::DataProcessing) return 0;
    const DataFields f(insn.word);
    if (!f.s) return 0;
    if (!f.Logical()) return kFlagAll;
    const bool shifter_carry = f.immediate ? Bits(insn.word, 11, 8) != 0 : !f.register_shift && !f.PlainRegister();
    return shifter_carry ? kFlagNZ | kFlagC : kFlagNZ;
}

// An instruction whose flags can be computed from registers it left behind.
struct FlagSource {
    enum class Restore : std::uint8_t {
        None,    // execute it again
        First,   // same, after computing the first operand from the result that replaced it
        Second,  // same for the second operand
        Result,  // N and Z of the result
    };

    std::uint32_t word = 0;
    std::uint32_t imm = 0;
    std::uint8_t flags = 0;  // those wanted, as FlagMask
    Class cls{};
    bool inverted = false;
    Restore restore = Restore::None;
};

// Where a trace may stop, flags that will be overwritten unread are not worth holding. This tells how to get them back.
struct FlagRecipe {
    std::uint32_t ordinal = 0;
    std::array<FlagSource, 3> sources;  // for N and Z, C, V
};

// Collects into a fresh trace. False when the first instruction cannot be fetched.
bool Collect(Trace& trace, const InstructionSource& memory, std::uint32_t pc);
void FindDeadLinks(Trace& trace);

// add_recipe(data) appends a default-initialized recipe and returns it for filling in.
void AnalyzeFlags(Trace& trace, void* data, FlagRecipe& (*add_recipe)(void*));
void RecoverFlags(const FlagRecipe& recipe, const std::uint32_t* registers, std::uint32_t& nzcv);

}  // namespace fastarm
