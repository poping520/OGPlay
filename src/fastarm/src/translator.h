#pragma once

#include "fastarm/address_space.h"
#include "fastarm/cpu.h"
#include "code_index.h"
#include "compact.h"
#include "decode.h"
#include "kernels.h"

#include <array>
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
    bool last : 1 = false;      // last slot of its guest instruction
    bool link : 1 = false;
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
// Kernels with superinstructions get two forms of a trace. Most traces start in compact form: its handlers do several
// ops each, which costs few dispatches and so few mispredictions, but more work per op because the operands are data.
// The host predicts a small loop well, so traces that make up a large share of the execution get the specialised form,
// with a handler for every combination of registers. The rest stays compact.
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

    // The owner tells every CpuOptions::profile_interval instructions or so which trace runs. Those with a large share of the execution
    // switch to specialised handlers, and back when that is over; every linked branch follows. Returns the new entry of
    // the trace, or zero if nothing changed. A flush changes nothing.
    std::uint32_t Sample(std::uint32_t pc, bool& flushed);

    // The pcs of traces that are compact again, until the owner has taken them out of the jump cache and cleared this.
    [[nodiscard]] std::vector<std::uint32_t>& Demoted() noexcept { return demoted_; }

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
    static constexpr std::uint32_t kSampleWindow = 256;
    static constexpr std::uint32_t kSmallWorkingSet = 3072;  // sampled op slots per window, ignoring duplicates
    static constexpr std::uint32_t kSample = 1024;           // as a share; also see PromotionShare

    struct Form {
        std::uint32_t header = kNone;
        std::uint32_t end = 0;  // behind its last slot
    };

    // Of all traces that would run the same specialised handlers, because to the host's branch prediction they are one.
    struct Profile {
        std::uint32_t share = 0;    // kSample for each hit, halved every kSampleWindow; as of `sampled`
        std::uint32_t sampled = 0;  // value of samples_
    };

    struct Trace {
        std::uint32_t entry = 0;  // where branches go, as from FindOrTranslate
        Form compact;             // if there is one
        Form specialised;
        Profile* profile = nullptr;      // once it is needed
        std::uint32_t incoming = kNone;  // list of the stubs of linked branches, doubly linked; see Link
    };

    void Build(std::uint32_t pc, Trace& trace, bool compact);
    bool Reserve();
    void Remove(std::unordered_map<std::uint32_t, Trace>::iterator position);
    void Unlink(std::uint32_t stub) noexcept;
    void Redirect(Trace& trace, std::uint32_t entry) noexcept;
    [[nodiscard]] std::uint64_t Signature(const Form& compact) const noexcept;
    [[nodiscard]] std::uint32_t Share(const Profile& profile) const noexcept;
    [[nodiscard]] std::uint32_t PromotionShare() const noexcept;
    void Review();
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
    std::vector<CompactOp> packs_;     // of the trace being built
    std::unordered_map<std::uint32_t, Trace> traces_;
    CodeIndex index_;
    std::vector<std::uint32_t> removed_;  // result of Invalidate
    std::uint32_t samples_ = 0;
    std::uint32_t distinct_ = 0;                      // ops of the traces seen in this window, once for each profile
    std::uint32_t working_set_ = ~0U;                 // smoothed over preceding windows
    std::array<std::uint32_t, 1024> recent_forms_{};  // translation hints only, never code or links
    std::unordered_map<std::uint64_t, Profile> profiles_;  // by signature
    std::vector<std::uint32_t> promoted_;                  // specialised headers of promoted traces, some removed since
    std::vector<std::uint32_t> demoted_;
};

}  // namespace fastarm
