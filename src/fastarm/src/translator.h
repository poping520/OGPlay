#pragma once

#include "fastarm/address_space.h"
#include "fastarm/cpu.h"
#include "kernels.h"

#include <cstdlib>
#include <memory>
#include <unordered_map>

namespace fastarm {

// Upper bound of guest instructions in one trace, and so of the budget overshoot inside a kernel.
inline constexpr std::uint32_t kMaxTraceInstructions = 64;

// Cold data for each op slot.
struct OpInfo {
    std::uint32_t pc = 0;       // guest instruction; trace start for header slots; target for LINK slots, which
                                // after linking are never run and hold the next stub of the target's list
    std::uint32_t insn = 0;     // instruction word; index of the branch op for LINK slots
    std::uint16_t ordinal = 0;  // instructions retired in this trace before this one
    bool last : 1 = false;      // last slot of its guest instruction, or of the batch
    bool link : 1 = false;
    bool batch : 1 = false;  // element of a batch
    bool tail : 1 = false;  // branch element of a batch, or its count slot; insn is zero if no instruction is behind it
};

// Translates guest code into traces of micro-ops and owns the op arena.
//
// A trace starts at one pc and follows straight-line code through not-taken conditional branches, direct
// unconditional branches and calls; taken conditional branches leave it. Slot layout: header, ops, LINK stubs.
// Flags are only dropped when no op that can leave the kernel sits between the writer and the overwriting one.
//
// Kernels with superinstructions get two forms of a trace. Every trace starts in compact form: runs of simple
// instructions become batches, which cost few dispatches and so few mispredictions, but more work per instruction.
// The kernel measures how much other code runs before the trace runs again, see FA_EPOCH_INSTRUCTIONS. Equal code
// at several addresses counts once, see FA_EPOCH_INSTRUCTIONS. A small working set is predicted well by the host and gets the specialised form, the rest stays compact.
class Translator {
public:
    Translator(const AddressSpace& memory, const Kernel& kernel, std::uint32_t capacity, CpuStats& stats);

    // Entry of the trace at `pc` in the format of JumpEntry::entry, translating if needed. False when `pc` cannot be fetched.
    // May flush the arena, which invalidates every op index held by the caller; `flushed` reports that.
    bool FindOrTranslate(std::uint32_t pc, std::uint32_t& entry, bool& flushed);

    [[nodiscard]] bool Contains(std::uint32_t pc) const { return traces_.contains(pc); }

    // Points the direct branch that owns `stub` at the trace of its target, which must have been translated.
    void Link(std::uint32_t stub) noexcept;

    // Switches the trace at `pc` to specialised handlers; every linked branch follows.
    bool Promote(std::uint32_t pc, std::uint32_t& entry, bool& flushed);

    // Switches it back, because the working set may have changed. Returns the new entry, or zero if nothing changed.
    std::uint32_t Demote(std::uint32_t pc) noexcept;

    void Flush() noexcept;

    [[nodiscard]] std::uint64_t* Ops() noexcept { return ops_.get(); }

    [[nodiscard]] const OpInfo& Info(std::uint32_t index) const noexcept { return info_[index]; }

private:
    static constexpr std::uint32_t kNone = ~0U;

    struct Trace {
        std::uint32_t entry = 0;        // where branches go, as JumpEntry::entry
        std::uint32_t compact = kNone;  // header of the compact form, if there is one
        std::uint32_t specialised = kNone;
        std::uint32_t incoming = kNone;  // list of the stubs of linked branches, through their OpInfo::pc
    };

    std::uint32_t Build(std::uint32_t pc, bool compact, bool& has_batches);
    bool Reserve();
    void Redirect(Trace& trace, std::uint32_t entry) noexcept;
    void SetDistance(std::uint32_t branch, std::uint32_t entry) noexcept;

    const AddressSpace& memory_;
    const Kernel& kernel_;
    CpuStats& stats_;
    std::uint32_t capacity_;
    std::uint32_t used_ = 0;

    struct Free {
        void operator()(void* memory) const noexcept { std::free(memory); }
    };

    // Allocated without touching the memory.
    std::unique_ptr<std::uint64_t[], Free> ops_;
    std::unique_ptr<OpInfo[], Free> info_;
    std::unordered_map<std::uint32_t, Trace> traces_;
    std::unordered_map<std::uint64_t, std::uint32_t> records_;  // record slots by TraceBuilder::Signature
};

}  // namespace fastarm
