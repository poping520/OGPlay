#pragma once

#include "fastarm/address_space.h"
#include "fastarm/cpu.h"
#include "code_index.h"
#include "decode.h"
#include "kernels.h"

#include <cstdlib>
#include <memory>
#include <unordered_map>
#include <vector>

namespace fastarm {

// Upper bound of guest instructions in one trace, and so of the budget overshoot inside a kernel.
inline constexpr std::uint32_t kMaxTraceInstructions = 64;

// Cold data for each op slot.
struct OpInfo {
    std::uint32_t pc = 0;       // guest instruction; trace start for header slots; target for LINK slots, or the
                                // next stub in the target's list once they are linked
    std::uint32_t insn = 0;     // as fetched; index of the branch op for LINK slots
    std::uint8_t ordinal = 0;   // instructions retired in this trace before this one
    std::uint8_t it = 0;        // its ITSTATE
    bool last : 1 = false;      // last slot of its guest instruction, or of the batch
    bool link : 1 = false;
    bool batch : 1 = false;  // element of a batch
    bool tail : 1 = false;   // branch element of a batch, or its count slot
    bool end : 1 = false;    // tail without an instruction: the trace goes on at pc
    bool stale : 1 = false;  // some flags are not held here, see FlagRecipe
    bool absorbs : 1 = false;  // also does an earlier instruction, see Absorbed
    bool linked : 1 = false;   // LINK slot whose branch goes to a trace, see Translator::Link
};

static_assert(sizeof(OpInfo) == 12 && kMaxTraceInstructions < 256);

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
    std::uint32_t header = 0;
    std::uint32_t ordinal = 0;
    std::array<FlagSource, 3> sources;  // for N and Z, C, V
};

// A shift done by the op of the load that replaces its result. It has to run on its own if the load cannot complete.
struct Absorbed {
    std::uint32_t op = 0;
    std::uint32_t pc = 0;
    std::uint32_t insn = 0;
    std::uint8_t it = 0;
};

// Translates guest code into traces of micro-ops and owns the op arena.
//
// All pcs have the format of Decoded::pc. A trace starts at one pc outside of IT blocks and follows straight-line code
// through not-taken conditional branches, direct unconditional branches and calls; taken conditional branches leave it.
// Slot layout: header, ops, LINK stubs.
// Invalidating guest code removes the traces made from it. Their slots stay unused until the arena is full and flushed
// as a whole, which also bounds everything else that grows with the number of translations.
// Flags are dropped when they are overwritten before anything reads them and, if the trace can end in between, the state
// at that point is enough to compute them.
//
// Kernels with superinstructions get two forms of a trace. Every trace starts in compact form: runs of simple
// instructions become batches, which cost few dispatches and so few mispredictions, but more work per instruction.
// The kernel measures how much other code runs before the trace runs again, see FA_EPOCH_INSTRUCTIONS. Equal code
// at several addresses counts once, see FA_EPOCH_INSTRUCTIONS. A small working set is predicted well by the host and gets the specialised form, the rest stays compact.
class Translator {
public:
    Translator(const InstructionSource& memory, const Kernel& kernel, std::uint32_t capacity, CpuStats& stats);

    // Entry of the trace at `pc`, as JumpEntry::entry but from the first op, translating if needed. False when `pc` cannot be fetched.
    // May flush the arena, which invalidates every op index held by the caller; `flushed` reports that.
    bool FindOrTranslate(std::uint32_t pc, std::uint32_t& entry, bool& flushed);

    [[nodiscard]] bool Contains(std::uint32_t pc) const { return traces_.contains(pc); }

    // Removes every trace that contains guest code in [start, end), at least; no trace may be running. Direct branches to
    // them become unresolved again. Returns the pcs where they started, which must not stay in the jump cache.
    const std::vector<std::uint32_t>& Invalidate(std::uint64_t start, std::uint64_t end);

    // Points the direct branch that owns `stub` at the trace of its target, which must have been translated.
    void Link(std::uint32_t stub) noexcept;

    // Switches the trace at `pc` to specialised handlers; every linked branch follows.
    bool Promote(std::uint32_t pc, std::uint32_t& entry, bool& flushed);

    // Switches it back, because the working set may have changed. Returns the new entry, or zero if nothing changed.
    std::uint32_t Demote(std::uint32_t pc) noexcept;

    // The guest is about to see its state at `op`. Completes the flags in `nzcv`. `registers` are those before the
    // instruction, or after it for a failed guard.
    void RecoverFlags(std::uint32_t op, const std::uint32_t* registers, std::uint32_t& nzcv) const;

    // The earlier instruction that `op` does as well; only if Info(op).absorbs.
    [[nodiscard]] Decoded AbsorbedBy(std::uint32_t op) const;

    void Flush() noexcept;

    [[nodiscard]] std::uint64_t* Ops() noexcept { return ops_; }

    // In front of the ops, so that the kernel reaches both from one register. Only the owner of the translator uses it.
    [[nodiscard]] JumpEntry* JumpCache() noexcept { return reinterpret_cast<JumpEntry*>(arena_.get()); }

    [[nodiscard]] const OpInfo& Info(std::uint32_t index) const noexcept { return info_[index]; }

private:
    static constexpr std::uint32_t kNone = ~0U;

    struct Form {
        std::uint32_t header = kNone;
        std::uint32_t end = 0;  // behind its last slot
    };

    struct Trace {
        std::uint32_t entry = 0;  // where branches go, as from FindOrTranslate
        Form compact;             // if there is one
        Form specialised;
        std::uint32_t incoming = kNone;  // list of the stubs of linked branches, doubly linked; see Link
    };

    Form Build(std::uint32_t pc, bool compact, bool& has_batches);
    bool Reserve();
    void Remove(std::unordered_map<std::uint32_t, Trace>::iterator position);
    void Unlink(std::uint32_t stub) noexcept;
    void Redirect(Trace& trace, std::uint32_t entry) noexcept;
    void SetDistance(std::uint32_t branch, std::uint32_t entry) noexcept;

    const InstructionSource& memory_;
    const Kernel& kernel_;
    CpuStats& stats_;
    std::uint32_t capacity_;
    std::uint32_t used_ = 0;

    struct Free {
        void operator()(void* memory) const noexcept { std::free(memory); }
    };

    // Allocated without touching the memory.
    std::unique_ptr<std::uint64_t[], Free> arena_;
    std::uint64_t* ops_;
    std::unique_ptr<OpInfo[], Free> info_;
    std::vector<FlagRecipe> recipes_;  // by header, then ordinal
    std::vector<Absorbed> absorbed_;   // by op
    std::unordered_map<std::uint32_t, Trace> traces_;
    CodeIndex index_;
    std::vector<std::uint32_t> removed_;                        // result of Invalidate
    std::unordered_map<std::uint64_t, std::uint32_t> records_;  // record slots by TraceBuilder::Signature
};

}  // namespace fastarm
