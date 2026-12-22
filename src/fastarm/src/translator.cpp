#include "translator.h"

#include "compact.h"
#include "decode.h"
#include "reference.h"
#include "neon.h"
#include "vfp.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <new>
#include <span>
#include <type_traits>

namespace fastarm {
namespace {

constexpr unsigned T = kTempRegister;

// A trace needs at most this many slots: header, ops of every instruction, and LINK stubs.
constexpr std::uint32_t kMaxTraceSlots = kMaxTraceInstructions * 16 + 16;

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
std::uint8_t FlagWrites(const Decoded& insn) {
    if (insn.cls == Class::Multiply) return Bit(insn.word, 20) ? kFlagNZ : 0;
    if (insn.cls == Class::VfpFlags) return kFlagAll;
    if (insn.cls != Class::DataProcessing) return 0;
    const DataFields f(insn.word);
    if (!f.s) return 0;
    if (!f.Logical()) return kFlagAll;
    const bool shifter_carry = f.immediate ? Bits(insn.word, 11, 8) != 0 : !f.register_shift && !f.PlainRegister();
    return shifter_carry ? kFlagNZ | kFlagC : kFlagNZ;
}

// Words of the VFP register file, as a set.
std::uint64_t VfpWords(unsigned first, bool wide) {
    return std::uint64_t{wide ? 3U : 1U} << first;
}

// Words that an instruction of registers only writes.
std::uint64_t VfpWrites(const Decoded& insn) {
    if (insn.cls == Class::VfpMove) return Bit(insn.word, 20) ? 0 : VfpWords(VfpMoveWord(insn.word), false);
    if (insn.cls == Class::VfpMovePair) {
        const unsigned m = VfpWord(Bits(insn.word, 3, 0), Bit(insn.word, 5), Bit(insn.word, 8));
        return Bit(insn.word, 20) ? 0 : VfpWords(m, true);
    }
    if (insn.cls != Class::VfpData) return 0;
    const VfpFields f = DecodeVfpData(insn.word);
    const bool wide = f.op == VfpOp::ToDouble || (f.wide && f.op != VfpOp::ToSingle && f.op != VfpOp::ToInt);
    return VfpWords(f.d, wide);
}

// Index of a VFP register in payloads, see FA_VFP_DEPTH_S.
constexpr std::uint32_t VfpIndex(unsigned word, bool wide) {
    return wide ? FA_CTX_VFP / 8 + word / 2 : FA_CTX_VFP / 4 + word;
}

// Part of a VFP group handler, in the order of the trees.
// The second row uses the result of the op before, which is still in a host register, for the operand in the name.
enum class VfpType : std::uint8_t {
    Load,
    Store,
    Add,
    Sub,
    Mul,
    Mla,
    Mls,
    StoreD,
    AddN,
    AddM,
    SubN,
    SubM,
    MulN,
    MulM,
    MlaN,
    MlaM,
    MlaD,
    MlsN,
    MlsM,
    MlsD,
    Count
};

struct VfpElement {
    static constexpr std::uint8_t kNoBase = 16;

    VfpType type{};
    bool wide = false;
    std::uint8_t base = kNoBase;  // of a transfer; 15: literal
    std::uint32_t payload = 0;    // without the address of a literal
    std::uint32_t address = 0;    // of a literal
};

// `depth` is that of the tree.
std::uint32_t VfpShapeIndex(const VfpType* types, unsigned count, unsigned depth) {
    constexpr auto kTypes = static_cast<std::uint32_t>(VfpType::Count);
    std::uint32_t index = 0;
    for (unsigned k = 0; k < count; ++k) {
        std::uint32_t subtree = 1;  // shapes that start with the same k + 1 elements
        for (unsigned level = k + 1; level < depth; ++level)
            subtree = 1 + kTypes * subtree;
        index += 1 + static_cast<std::uint32_t>(types[k]) * subtree;
    }
    return index;
}

// The variant of a data processing or store element behind an op that left register `result` in the host register.
VfpType Forwarded(VfpType type, std::uint32_t payload, std::uint32_t result) {
    const bool n = (payload & 0xFF) == result;
    const bool m = (payload >> 8 & 0xFF) == result;
    const bool d = payload >> 24 == result;
    switch (type) {
    case VfpType::Store: return d ? VfpType::StoreD : type;
    case VfpType::Add: return n ? VfpType::AddN : m ? VfpType::AddM : type;
    case VfpType::Sub: return n ? VfpType::SubN : m ? VfpType::SubM : type;
    case VfpType::Mul: return n ? VfpType::MulN : m ? VfpType::MulM : type;
    case VfpType::Mla: return n ? VfpType::MlaN : m ? VfpType::MlaM : d ? VfpType::MlaD : type;
    case VfpType::Mls: return n ? VfpType::MlsN : m ? VfpType::MlsM : d ? VfpType::MlsD : type;
    default: return type;
    }
}

struct FlagEffects {
    std::uint8_t reads = 0;
    std::uint8_t writes = 0;
};

// `recoverable`: flags that need not be held for the case that the trace ends here, see FlagRecipe.
FlagEffects EffectsOf(const Instruction& insn, std::uint8_t recoverable) {
    FlagEffects effects{.writes = FlagWrites(insn)};
    const unsigned condition = insn.word >> 28;
    const auto stop = static_cast<std::uint8_t>(kFlagAll & ~recoverable);
    if (insn.cls == Class::DataProcessing) {
        const DataFields f(insn.word);
        if (f.UsesCarry() || f.Rrx()) effects.reads |= kFlagC;
    } else if (insn.cls == Class::Slow || insn.cls == Class::Helper ||
               (insn.cls >= Class::Exclusive && insn.cls <= Class::NeonMemory) || insn.cls == Class::VfpControl) {
        effects.reads = kFlagAll;
    } else if (IsTransfer(insn.cls)) {
        effects.reads = stop;
        const bool indexed = insn.cls == Class::Single && Bit(insn.word, 25);
        if (indexed && Bits(insn.word, 6, 5) == 3 && Bits(insn.word, 11, 7) == 0) effects.reads |= kFlagC;  // RRX
    }
    switch (insn.flow) {
    case Flow::Next:
    case Flow::Follow:
    case Flow::KnownReturn: break;
    case Flow::Return: effects.reads |= stop; break;
    default: effects.reads = kFlagAll; break;
    }
    if (condition < 14) {
        effects.writes = 0;
        effects.reads |= ConditionReads(condition);
    }
    return effects;
}

// How a flag could be computed again from the registers behind the instruction that set it.
struct FlagOrigin {
    FlagSource source;
    std::uint32_t needs = 0;  // registers that must not change; bit 31: impossible
};

constexpr std::uint32_t kImpossible = 1U << 31;

FlagOrigin OriginOf(const Instruction& insn, std::uint8_t flag) {
    FlagOrigin origin{
        {.word = insn.word | 14U << 28, .imm = insn.imm, .flags = flag, .cls = insn.cls, .inverted = insn.inverted},
        kImpossible};
    if (insn.word >> 28 < 14) return origin;
    const std::uint32_t written = MayWrite(insn.word, insn.cls);
    if (insn.cls == Class::DataProcessing) {
        const DataFields f(insn.word);
        const RegisterUse use = DataUse(insn.word);
        const std::uint32_t reads = use.reads;
        if (!f.UsesCarry() && !f.Rrx() && (reads >> 15) == 0) {
            if ((reads & written) == 0) {
                origin.needs = reads;
                return origin;
            }
            // The overwritten operand follows from the result.
            const bool first = f.rn == f.rd && (f.immediate || f.rm != f.rd);
            const bool second = f.rm == f.rd && f.rn != f.rd && !f.immediate;
            const bool simple = f.immediate || f.PlainRegister();
            const bool add = f.opcode == 4;
            const bool subtract = f.opcode == 2;
            if (simple && (first || second) && (add || subtract || (f.opcode == 3 && f.immediate))) {
                origin.source.restore = first ? FlagSource::Restore::First : FlagSource::Restore::Second;
                origin.needs = reads | written;
                return origin;
            }
        }
    }
    if (flag == kFlagNZ && written != 0) {
        origin.source.restore = FlagSource::Restore::Result;
        origin.needs = written;
    }
    return origin;
}

class TraceBuilder {
public:
    TraceBuilder(const InstructionSource& memory, const Kernel& kernel, std::uint64_t* ops, OpInfo* info,
                 std::vector<FlagRecipe>& recipes, std::vector<Absorbed>& absorbed, std::vector<CompactOp>& packs,
                 std::uint32_t header, bool compact)
        : memory_(memory), kernel_(kernel), ops_(ops), info_(info), recipes_(recipes), absorbed_(absorbed),
          packs_(packs), header_(header), next_(header + 1), published_(compact ? kAllPublished : 0),
          compact_(compact) {}

    // Returns the number of guest instructions, zero when the first one cannot be fetched.
    std::uint32_t Build(std::uint32_t pc, std::span<std::uint32_t> recent_forms) {
        if (!Collect(pc)) return 0;
        if (compact_ && RepeatedBody(recent_forms)) {
            compact_ = false;
            published_ = 0;
        }
        SinkFlags();
        SinkCompares();
        FindDeadLinks();
        AnalyzeFlags();
        info_[header_] = {.pc = pc, .ordinal = static_cast<std::uint8_t>(count_)};
        packs_.clear();
        ops_[header_] = 0;
        while (ordinal_ < count_)
            EmitNext();
        if (fall_through_) {
            ordinal_ = count_ - 1;
            EmitJump(resume_pc_);
        }
        for (std::uint32_t i = 0; i < pending_count_; ++i) {
            const Pending& link = pending_[i];
            SetImmediate(link.op + 1, (next_ - 1 - link.op) * 8);
            info_[next_] = {.pc = link.target, .insn = link.op, .link = true};
            ops_[next_] = kernel_.encode({.id = OpId::LINK});
            ++next_;
        }
        if (compact_) EncodeCompact();
        return count_;
    }

    [[nodiscard]] std::uint32_t End() const noexcept { return next_; }

    [[nodiscard]] bool Compact() const noexcept { return compact_; }

    // Enters all guest code this form depends on, including instructions that left no op.
    void AddTo(CodeIndex& index) const {
        std::uint32_t previous = ~0U;  // neighbours mostly share a granule
        for (std::uint32_t i = 0; i < count_; ++i) {
            const std::uint32_t first = instructions_[i].pc >> CodeIndex::kGranuleBits;
            const std::uint32_t last = ((instructions_[i].next & ~1U) - 1) >> CodeIndex::kGranuleBits;
            if (first != previous) index.Add(first, header_);
            if (last != first) index.Add(last, header_);
            previous = last;
        }
    }

private:
    static constexpr std::uint32_t kAllPublished = 0x7FFF;
    static constexpr std::uint32_t kNoLiteral = ~0U;  // not aligned
    static constexpr std::uint32_t kNoResult = ~0U;

    struct Pending {
        std::uint32_t op;
        std::uint32_t target;
    };

    struct Operand {
        bool immediate;
        std::uint32_t value;  // immediate, or register number
    };

    // Clones and unrolled code can reuse handlers many times before even one sample.
    // A collision only affects the choice of form. Each trace still gets its own
    // operands, links and invalidation records.
    bool RepeatedBody(std::span<std::uint32_t> recent_forms) const noexcept {
        if (count_ < 6) return false;
        std::uint32_t signature = count_;
        for (std::uint32_t i = 0; i < count_; ++i) {
            const auto& insn = instructions_[i];
            // The tail after a trap or side exit might never run (including padding).
            // Leave these traces to the execution samples.
            if (insn.cls == Class::Slow || insn.flow == Flow::SideExit) return false;
            const auto word = insn.cls == Class::Branch ? insn.word & 0xFF000000U : insn.word;
            signature = (signature ^ word) * 0x9E3779B1U;
        }
        auto& slot = recent_forms[(std::uint64_t{signature} * recent_forms.size()) >> 32];
        if (std::exchange(slot, signature) == signature) return true;

        // Estimate the number of distinct adjacent instruction pairs within the trace.
        if (count_ < 24) return false;
        std::array<std::uint64_t, 4> seen{};
        for (std::uint32_t i = 1; i < count_; ++i) {
            const auto pair = std::uint64_t{instructions_[i - 1].raw} << 32 | instructions_[i].raw;
            const auto bit = pair * 0x9E3779B97F4A7C15ULL >> 56;
            seen[bit / 64] |= std::uint64_t{1} << (bit % 64);
        }
        unsigned distinct = 0;
        for (auto bits : seen)
            distinct += std::popcount(bits);
        return distinct * 2 <= count_;
    }

    bool InTrace(std::uint32_t pc) const {
        for (std::uint32_t i = 0; i < count_; ++i) {
            if (instructions_[i].pc == pc) return true;
        }
        return false;
    }

    static bool IsReturn(std::uint32_t word, Class cls) {
        constexpr unsigned kLr = 14;
        constexpr unsigned kSp = 13;
        switch (cls) {
        case Class::BranchRegister: return Bits(word, 7, 4) == 1 && Bits(word, 3, 0) == kLr;
        case Class::DataProcessing: return (word & 0x0FFFFFFF) == 0x01A0F00E;  // mov pc, lr
        case Class::Single:
        case Class::Multiple: return Bits(word, 19, 16) == kSp;
        default: return false;
        }
    }

    static bool WritesPc(std::uint32_t word, Class cls) {
        switch (cls) {
        case Class::BranchRegister: return true;
        case Class::DataProcessing: return !DataFields(word).Compare() && Bits(word, 15, 12) == 15;
        case Class::Single: return Bits(word, 15, 12) == 15;
        case Class::Multiple: return Bit(word, 20) && Bit(word, 15);
        case Class::TableBranch: return true;
        default: return false;
        }
    }

    // Can the trace take the whole IT block behind the IT instruction at `pc`? Traces start and end outside of blocks.
    bool FitsItBlock(const Decoded& insn) const {
        const std::uint32_t size = 4 - static_cast<std::uint32_t>(std::countr_zero(insn.it & 15U));
        if (count_ + 1 + size > kMaxTraceInstructions) return false;
        std::uint32_t pc = insn.next;
        for (std::uint32_t i = 0; i < size; ++i) {
            std::uint32_t raw = 0;
            if (!memory_.Fetch(pc, raw)) return false;
            pc += raw >> 16 != 0 ? 4 : 2;
        }
        return true;
    }

    bool Collect(std::uint32_t pc) {
        std::uint32_t raw = 0;
        std::uint32_t it = 0;
        bool lr_known = false;
        std::uint32_t lr_value = 0;
        std::uint32_t returns[kMaxTraceInstructions];
        std::uint32_t return_count = 0;
        const auto stop_at = [this](std::uint32_t address) {
            fall_through_ = true;
            resume_pc_ = address;
        };
        while (true) {
            if (count_ == kMaxTraceInstructions || !memory_.Fetch(pc, raw)) {
                stop_at(pc);
                return count_ != 0;
            }
            Instruction insn{Decode(pc, raw, it)};
            insn.cls = Classify(insn);
            insn.raw = raw;
            insn.it_state = static_cast<std::uint8_t>(it);
            const bool always = insn.word >> 28 == 14;
            std::uint32_t following = insn.next;
            bool ends = false;
            if (it == 0 && insn.it != 0 && !FitsItBlock(insn)) {
                stop_at(count_ != 0 ? pc : insn.next);
                if (count_ != 0) return true;
                insn.cls = Class::Slow;  // leaves the kernel with the ITSTATE set
                ends = true;
            } else if (insn.cls == Class::Branch) {
                insn.target = insn.imm;
                if (!always) {
                    insn.flow = Flow::SideExit;
                } else if (insn.target == pc || InTrace(insn.target)) {
                    insn.flow = Flow::Leave;
                    ends = true;
                } else {
                    insn.flow = Flow::Follow;
                    following = insn.target;
                }
            } else if (insn.cls == Class::CompareBranch) {
                insn.target = insn.imm;
                insn.flow = Flow::SideExit;
            } else if (WritesPc(insn.word, insn.cls)) {
                insn.flow = Flow::Indirect;
                ends = always;
                if (always && return_count != 0 && IsReturn(insn.word, insn.cls)) {
                    // MOV PC, LR stays in Thumb state even if an A32 call left the address.
                    const std::uint32_t state = insn.cls == Class::DataProcessing && insn.Thumb() ? 1 : 0;
                    insn.target = returns[--return_count] | state;
                    const bool reads_lr = insn.cls == Class::BranchRegister || insn.cls == Class::DataProcessing;
                    const bool known = reads_lr && lr_known && (lr_value | state) == insn.target;
                    insn.flow = known ? Flow::KnownReturn : Flow::Return;
                    following = insn.target;
                    ends = false;
                }
            } else if (insn.cls == Class::Slow && always && Bits(insn.word, 27, 20) == 0x7F) {
                ends = true;  // UDF and neighbours; whatever follows is not code
                stop_at(insn.next);
            }
            if (insn.flow == Flow::Follow && Bit(insn.word, 24)) {
                returns[return_count++] = insn.next;
                lr_known = true;
                lr_value = insn.next;
            } else if (Bit(MayWrite(insn.word, insn.cls), 14)) {
                lr_known = false;
            }
            it = insn.it;
            instructions_[count_++] = insn;
            if (ends) return true;
            pc = following;
        }
    }

    // Moves a flag-setting instruction down to the conditional branch that uses it when only independent register
    // operations lie between, so that both can share a dispatch.
    void SinkFlags() {
        constexpr std::uint32_t kReach = 4;
        for (std::uint32_t branch = 2; branch < count_; ++branch) {
            if (instructions_[branch].cls != Class::Branch || instructions_[branch].flow != Flow::SideExit) continue;
            std::uint32_t reads = 0;
            std::uint32_t writes = 0;
            bool compares = false;
            for (std::uint32_t i = branch; i-- > 0 && branch - i <= kReach + 1;) {
                const Instruction insn = instructions_[i];
                if (insn.flow != Flow::Next) break;
                if (insn.cls == Class::VfpFlags && insn.word >> 28 == 14 && !compares) {
                    MoveDown(i, branch - 1);
                    break;
                }
                compares = compares || insn.cls == Class::VfpCompare;
                const RegisterUse use = UseOf(insn.word, insn.cls);
                if (use.pure) {
                    reads |= use.reads;
                    writes |= use.writes;
                    continue;
                }
                if (insn.cls != Class::DataProcessing || insn.word >> 28 != 14 || !Bit(insn.word, 20)) break;
                const RegisterUse setter = DataUse(insn.word);
                if ((setter.writes & (reads | writes)) != 0 || (setter.reads & writes) != 0) break;
                MoveDown(i, branch - 1);
                break;
            }
        }
    }

    void MoveDown(std::uint32_t from, std::uint32_t to) {
        std::rotate(instructions_ + from, instructions_ + from + 1, instructions_ + to + 1);
    }

    // Moves a VFP comparison down to the instruction that fetches its result, for the same reason.
    void SinkCompares() {
        constexpr std::uint32_t kReach = 4;
        for (std::uint32_t flags = 1; flags < count_; ++flags) {
            if (instructions_[flags].cls != Class::VfpFlags) continue;
            std::uint64_t writes = 0;
            for (std::uint32_t i = flags; i-- > 0 && flags - i <= kReach + 1;) {
                const Instruction& insn = instructions_[i];
                if (insn.flow != Flow::Next || !UseOf(insn.word, insn.cls).pure) break;
                writes |= VfpWrites(insn);
                if (insn.cls != Class::VfpCompare) continue;
                const VfpFields f = DecodeVfpData(insn.word);
                if (((VfpWords(f.d, f.wide) | VfpWords(f.m, f.wide)) & writes) == 0) MoveDown(i, flags - 1);
                break;
            }
        }
    }

    void FindDeadLinks() {
        constexpr std::uint32_t kLinkRegister = 1U << 14;
        bool overwritten = false;
        for (std::uint32_t i = count_; i-- > 0;) {
            Instruction& insn = instructions_[i];
            if (insn.cls == Class::Branch && insn.flow == Flow::Follow) {
                if (!Bit(insn.word, 24)) continue;
                insn.dead_link = overwritten;
                overwritten = true;
            } else if (insn.flow == Flow::KnownReturn &&
                       (insn.cls == Class::BranchRegister || insn.cls == Class::DataProcessing)) {
                continue;  // folded
            } else {
                const RegisterUse use = UseOf(insn.word, insn.cls);
                overwritten = overwritten && insn.flow == Flow::Next && use.pure && (use.reads & kLinkRegister) == 0;
            }
        }
    }

    // Finds the flags the host must hold after each instruction. Most flags that Thumb code sets are overwritten unread,
    // but a load or store between may fault and show them. If they can be computed from the registers as they are
    // there, the fault does so and the code in the trace does not have to.
    void AnalyzeFlags() {
        constexpr std::uint8_t kFlags[] = {kFlagNZ, kFlagC, kFlagV};
        std::uint8_t recoverable[kMaxTraceInstructions];
        std::uint8_t setters[kMaxTraceInstructions][3];
        std::uint32_t needs[] = {kImpossible, kImpossible, kImpossible};
        std::uint8_t setter[3] = {};
        for (std::uint32_t i = 0; i < count_; ++i) {
            const Instruction& insn = instructions_[i];
            const auto valid = [&needs] {
                unsigned mask = 0;
                for (unsigned f = 0; f < 3; ++f)
                    mask |= needs[f] < kImpossible ? kFlags[f] : 0U;
                return static_cast<std::uint8_t>(mask);
            };
            recoverable[i] = valid();
            std::copy(std::begin(setter), std::end(setter), setters[i]);
            const std::uint32_t written = MayWrite(insn.word, insn.cls);
            for (std::uint32_t& registers : needs)
                registers = (registers & written) != 0 ? kImpossible : registers;
            // A failed guard shows the registers as they are after the instruction.
            if (insn.flow == Flow::Return) recoverable[i] = valid();
            const std::uint8_t flags = FlagWrites(insn);
            const bool unknown = insn.cls == Class::Slow || insn.cls == Class::Helper;
            const bool shift = insn.cls == Class::DataProcessing && DataFields(insn.word).register_shift;
            for (unsigned f = 0; f < 3; ++f) {
                if ((flags & kFlags[f]) != 0) {
                    needs[f] = OriginOf(insn, kFlags[f]).needs;
                    setter[f] = static_cast<std::uint8_t>(i);
                } else if (unknown || (flags != 0 && shift && kFlags[f] == kFlagC)) {
                    needs[f] = kImpossible;
                }
            }
        }
        std::uint8_t live = kFlagAll;
        for (std::uint32_t i = count_; i-- > 0;) {
            Instruction& insn = instructions_[i];
            insn.live_flags = live;
            const FlagEffects effects = EffectsOf(insn, recoverable[i]);
            live = static_cast<std::uint8_t>((live & ~effects.writes) | effects.reads);
            if (IsTransfer(insn.cls) || insn.flow == Flow::Return) {
                insn.stale_flags = static_cast<std::uint8_t>(kFlagAll & ~live);
            }
        }
        for (std::uint32_t i = 0; i < count_; ++i) {
            const std::uint8_t stale = instructions_[i].stale_flags;
            if (stale == 0) continue;
            FlagRecipe recipe{.header = header_, .ordinal = i};
            for (unsigned f = 0; f < 3; ++f) {
                if ((stale & kFlags[f]) != 0)
                    recipe.sources[f] = OriginOf(instructions_[setters[i][f]], kFlags[f]).source;
            }
            recipes_.push_back(recipe);
        }
    }

    // Emits at least one instruction.
    void EmitNext() {
        if (!EmitConditionalGroup()) EmitSome(count_);
    }

    // Emits at least one instruction before `limit`.
    void EmitSome(std::uint32_t limit) {
        if (StartsVfp(limit)) {
            EmitVfpRun(limit);
        } else if (const std::uint32_t end = CallEnd(limit); end != ordinal_) {
            BeginCall();
            for (; ordinal_ < end; ++ordinal_) {
                EmitNonVfp();
                // RETURN belongs to the last instruction in the call, even at the end of a trace.
                if (ordinal_ + 1 == end) EndCall();
            }
        } else {
            EmitNonVfp();
            ++ordinal_;
        }
    }

    void EmitNonVfp() {
        const std::uint32_t first = next_;
        const Instruction& insn = instructions_[ordinal_];
        EmitInstruction(insn);
        Unpublish(insn);
        if (!UseOf(insn.word, insn.cls).pure) vfp_result_ = kNoResult;  // the slow path does not preserve it
        if (next_ != first) info_[next_ - 1].last = true;
    }

    // Several instructions under one condition, as in an IT block, share a branch if one of them needs it anyway.
    bool EmitConditionalGroup() {
        const unsigned condition = instructions_[ordinal_].word >> 28;
        if (condition >= 14) return false;
        std::uint32_t end = ordinal_;
        bool branches = false;
        while (end < count_) {
            const Instruction& insn = instructions_[end];
            if (insn.word >> 28 != condition || insn.cls == Class::Helper || insn.cls == Class::Slow ||
                insn.flow != Flow::Next) {
                break;
            }
            ++end;
            if (IsTransfer(insn.cls) || (kernel_.fused && IsVfp(insn.cls))) branches = true;
            if (FlagWrites(insn) != 0) break;
        }
        if (!branches || end - ordinal_ < 2) return false;
        const std::uint32_t skip = BeginSkip(condition);
        info_[skip].last = true;
        merge_barrier_ = next_;
        group_condition_ = condition;
        while (ordinal_ < end)
            EmitSome(end);
        group_condition_ = 14;
        EndSkip(skip);
        return true;
    }

    // In compact traces registers are always up to date in Context.
    void Unpublish(const Instruction& insn) {
        if (!compact_) published_ &= ~std::uint32_t{MayWrite(insn.word, insn.cls)};
    }

    OpInfo InstructionInfo(std::uint32_t ordinal) const {
        assert(ordinal < count_);
        const Instruction& insn = instructions_[ordinal];
        return {.pc = insn.pc,
                .insn = insn.raw,
                .ordinal = static_cast<std::uint8_t>(ordinal),
                .it = insn.it_state,
                .stale = insn.stale_flags != 0};
    }

    // The condition left to test.
    unsigned Condition(const Instruction& insn) const {
        const unsigned condition = insn.word >> 28;
        return condition == group_condition_ ? 14 : condition;
    }

    // Chooses the handlers of a compact trace.
    void EncodeCompact() {
        ChooseShapes(packs_);
        for (const CompactOp& pack : packs_) {
            const std::uint32_t slot = pack.slot;
            MicroOp op = pack.op;
            const unsigned condition = ConditionOf(op);
            op.imm = static_cast<std::uint32_t>(ops_[slot] >> 32);
            if (const std::uint32_t alu = AluParameters(op); alu != 0) {
                op.imm = alu;
                if (kOpArity[static_cast<std::size_t>(op.id)] == 2) op.c = op.b;  // the operand of a move is m
            }
            switch (op.id) {
            case OpId::MOVCC: op.imm = ConditionMask(op.b); break;
            case OpId::SKIP: op.imm |= ConditionMask(op.a) << 16; break;
            case OpId::VBLOCK_LD:
            case OpId::VBLOCK_ST:
            case OpId::VBLOCK_STD:
            case OpId::S_LOAD_A:
            case OpId::D_LOAD_A:
                op.b = op.a & 15;
                op.a >>= 4;
                break;
            default: break;
            }
            ops_[slot] = kernel_.encode_compact(op, pack.shape);
            if (HasCountSlot(op.id)) {
                const std::uint32_t mask = condition < 16 ? ConditionMask(condition) : 0;
                const auto retired = static_cast<std::uint32_t>(ops_[slot + 1]);
                ops_[slot + 1] = (ops_[slot + 1] & ~std::uint64_t{0xFFFFFFFF}) | retired << 16 | mask;
            }
        }
    }

    // Takes the last op back, for one that does its work as well.
    void Retract() {
        --next_;
        if (compact_ && !in_call_) packs_.pop_back();
    }

    static bool HasCountSlot(OpId id) {
        switch (id) {
        case OpId::BCC:
        case OpId::CBZ:
        case OpId::CBNZ:
        case OpId::JUMP:
        case OpId::GUARD:
        case OpId::CMP_BCC:
        case OpId::CMPI_BCC:
        case OpId::SUBSI_BCC:
        case OpId::TSTI_BCC:
        case OpId::LDR1_GUARD:
        case OpId::TBB:
        case OpId::TBH: return true;
        default: return id >= OpId::VCMPB_S && id <= OpId::VCMPBE_D_M;
        }
    }

    // Can only be done in the format of specialised traces.
    bool NeedsCall(const Instruction& insn) const {
        if (insn.cls == Class::Barrier) return Bits(insn.word, 7, 4) != 5;
        return (insn.cls >= Class::NeonData && insn.cls <= Class::NeonMemory) || insn.cls == Class::Saturate;
    }

    // Where a sequence of ops in that format ends that starts here. It goes on over simple instructions to the next one
    // that needs it, because changing the format costs more.
    std::uint32_t CallEnd(std::uint32_t limit) const {
        std::uint32_t end = ordinal_;
        if (!compact_ || !NeedsCall(instructions_[ordinal_])) return end;
        for (std::uint32_t i = ordinal_; i < limit; ++i) {
            const Instruction& insn = instructions_[i];
            if (NeedsCall(insn)) {
                end = i + 1;
            } else if (insn.flow != Flow::Next || (insn.cls != Class::DataProcessing && insn.cls != Class::Single &&
                                                   insn.cls != Class::MoveWide && insn.cls != Class::Nop)) {
                break;
            }
        }
        return end;
    }

    void BeginCall() {
        Emit(OpId::CALL, 0, 0, 0);
        in_call_ = true;
    }

    void EndCall() {
        Emit(OpId::RETURN, 0, 0, 0);
        info_[next_ - 1].last = true;
        in_call_ = false;
    }

    std::uint32_t Emit(MicroOp op) {
        if (kFloatOp[static_cast<std::size_t>(op.id)]) op.prepared = std::exchange(environment_, true);
        if (op.id == OpId::SLOW) environment_ = false;  // SVC, see HookScope
        const std::uint32_t index = next_++;
        assert(index < header_ + kMaxTraceSlots);
        if (compact_ && !in_call_) {
            const CompactOp* const previous = packs_.empty() ? nullptr : &packs_.back();
            const bool follows =
                previous != nullptr && previous->slot + (HasCountSlot(previous->op.id) ? 2 : 1) == index;
            packs_.push_back({op, index, follows, 0});
            ops_[index] = std::uint64_t{op.imm} << 32;
        } else {
            ops_[index] = kernel_.encode(op);
        }
        last_op_ = op;
        info_[index] = InstructionInfo(ordinal_);
        return index;
    }

    std::uint32_t Emit(OpId id, unsigned a, unsigned b, unsigned c, std::uint32_t imm = 0) {
        return Emit(
            MicroOp{id, static_cast<std::uint8_t>(a), static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(c), imm});
    }

    void SetImmediate(std::uint32_t op, std::uint32_t imm) {
        ops_[op] = (ops_[op] & 0xFFFFFFFFU) | (std::uint64_t{imm} << 32);
    }

    void EmitCountSlot() {
        const std::uint32_t index = next_++;
        ops_[index] = ordinal_ + 1;
        info_[index] = info_[index - 1];
    }

    // A compact trace may be redirected, so even its branches to itself have to be links.
    bool IsLoop(std::uint32_t target) const { return kernel_.fused && !compact_ && target == info_[header_].pc; }

    void EmitJump(std::uint32_t target) {
        const std::uint32_t op = Emit(IsLoop(target) ? OpId::JUMP_LOOP : OpId::JUMP, 0, 0, 0);
        EmitCountSlot();
        if (IsLoop(target)) return;
        pending_[pending_count_++] = {op, target};
    }

    // The op emitted just before, if every path to the next op runs through it.
    const MicroOp* FusionCandidate() const {
        return kernel_.fused && next_ > header_ + 1 && next_ != merge_barrier_ ? &last_op_ : nullptr;
    }

    void EmitConditionalBranch(unsigned condition, std::uint32_t target) {
        const MicroOp* const previous = FusionCandidate();
        const bool loop = IsLoop(target);
        MicroOp op{.id = OpId::BCC, .a = static_cast<std::uint8_t>(condition)};
        const auto cc = static_cast<std::uint8_t>(condition);
        if (previous != nullptr) {
            const MicroOp& p = *previous;
            switch (p.id) {
            case OpId::SUBSI:
                if (p.a == T) op = {.id = OpId::CMPI_BCC, .a = p.b, .b = cc, .imm = p.imm};
                if (p.a == p.b) op = {.id = OpId::SUBSI_BCC, .a = p.a, .b = cc, .imm = p.imm};
                break;
            case OpId::SUBS:
                // CMP with a shifted operand still needs T, which is then op b.
                if (p.a == T) op = {.id = OpId::CMP_BCC, .a = p.b, .b = p.c, .c = cc};
                break;
            case OpId::TSTI:
            case OpId::NZ:
                if (ConditionReads(condition) == kFlagNZ) {
                    op = {.id = OpId::TSTI_BCC, .a = p.a, .b = cc, .imm = p.id == OpId::NZ ? ~0U : p.imm};
                }
                break;
            default:
                if (p.id < OpId::VCMPF_S || p.id > OpId::VCMPFE_D_M) break;
                op = {.id = Plus(OpId::VCMPB_S, p.id, OpId::VCMPF_S), .a = cc, .imm = p.imm};
                environment_ = p.prepared;
                break;
            }
        }
        if (op.id != OpId::BCC) Retract();
        if (loop) {
            op.id = op.id >= OpId::VCMPB_S     ? Plus(OpId::VCMPB_S_LOOP, op.id, OpId::VCMPB_S)
                    : op.id == OpId::BCC       ? OpId::BCC_LOOP
                    : op.id == OpId::CMP_BCC   ? OpId::CMP_BCC_LOOP
                    : op.id == OpId::CMPI_BCC  ? OpId::CMPI_BCC_LOOP
                    : op.id == OpId::SUBSI_BCC ? OpId::SUBSI_BCC_LOOP
                                               : OpId::TSTI_BCC_LOOP;
        }
        const std::uint32_t index = Emit(op);
        EmitCountSlot();
        if (!loop) pending_[pending_count_++] = {index, target};
    }

    // Was the last op the LDR1 that fetched the jump target?
    bool LastLoadsTarget(unsigned reg) const {
        const MicroOp* const previous = FusionCandidate();
        return reg == T && previous != nullptr && previous->id == OpId::LDR1 && previous->a == T;
    }

    // Indirect transfer to the register `reg`.
    void EmitIndirect(const Instruction& insn, unsigned reg) {
        if (insn.flow == Flow::KnownReturn) return;
        if (insn.flow == Flow::Return) {
            const bool popped = LastLoadsTarget(reg);
            if (popped) Retract();
            Emit(popped ? OpId::LDR1_GUARD : OpId::GUARD, popped ? 0 : reg, 0, 0, insn.target);
            EmitCountSlot();
            if (insn.stale_flags != 0) ops_[next_ - 1] |= std::uint64_t{FA_GUARD_STALE} << 32;
            return;
        }
        if (LastLoadsTarget(reg)) {
            Retract();
            Emit(OpId::LDR1_BXR, 0, 0, 0, ordinal_ + 1);
            return;
        }
        if (const MicroOp* const p = FusionCandidate(); reg == T && p != nullptr && p->id == OpId::LDR_R && p->a == T) {
            Retract();
            Emit(OpId::JUMP_TABLE, p->b, p->c, 0, p->imm | ((ordinal_ + 1) << 8));
            return;
        }
        Emit(OpId::BXR, reg, 0, 0, ordinal_ + 1);
    }

    // Table layout follows the assembler macros. Only the translator sees register numbers,
    // lane indices and the source encoding. No host instructions are generated here.
    struct VectorHandlers {
#define VECTOR(name, count, ...) std::uint32_t name[count];
#include "neon_ops.def"
#undef VECTOR
    };

    void Vector(unsigned offset, unsigned index, std::uint32_t payload, unsigned result = 0) {
        const auto slot = offset / 4 + index;
        Emit(OpId::NEON, slot & 255, slot >> 8, result, payload);
    }

    void EmitNeon(std::uint32_t word) {
        using enum NeonOp;
        const auto f = DecodeNeon(word);
        const auto op = f.op;
        const bool q = f.count * f.bits == 128;
        if (op == Invalid) {
            Emit(OpId::SLOW, 0, 0, 0);
            return;
        }
        const unsigned shape = 2 * (std::countr_zero(f.bits) - 3) + q;
        auto n = 8 * f.n, m = 8 * f.m;
        if (op == Shl || op == RShl || op == QShl || op == QRShl) std::swap(n, m);
        if (f.scalar) m += f.shift * 4;
        const auto payload = n | (m << 8) | (f.d << 19);
        // A SIMD handler can leave FPCR in standard mode. The next scalar op must check it.
        if (op >= FAdd) environment_ = false;
#define OFFSET(name) offsetof(VectorHandlers, name)
        // The immediate predecessor may still have the exact D or Q result in v0. A
        // memory op never advertises one: its slow path can resume with a different v0.
        const unsigned tag = q ? 64 : 32;
        const unsigned result = tag + f.d;
        const auto* prev = FusionCandidate();
        const unsigned last = prev && prev->id == OpId::NEON ? prev->c : 0;
        if (op == Orr && f.n == f.m) {
            Vector(last == tag + f.n ? OFFSET(CopyLast) : OFFSET(Copy), q, payload, result);
            return;
        }
        if (!f.scalar && (last == tag + f.n || last == tag + f.m) &&
            (op == Eor || (op == Add && f.bits == 32) || op == FAdd || op == FMul)) {
            const unsigned other = last == tag + f.n ? m : n;
            Vector(op == Eor    ? OFFSET(XorLast)
                   : op == Add  ? OFFSET(AddLast)
                   : op == FAdd ? OFFSET(FAddLast)
                                : OFFSET(FMulLast),
                   q, other | (f.d << 19), result);
            return;
        }
        if (f.scalar) {
            if (op == FMul || op == FMla || op == FMls) {
                Vector(op == FMul   ? OFFSET(FMulLane)
                       : op == FMla ? OFFSET(FMlaLane)
                                    : OFFSET(FMlsLane),
                       q, payload, result);
                return;
            }
        } else
            switch (op) {
#define ALU(name, variants)                                                                                            \
    case name: Vector(OFFSET(name), shape + f.u * variants, payload, result); return
                ALU(Trn, 0);
                ALU(Zip, 0);
                ALU(Uzp, 0);
                ALU(Add, 0);
                ALU(Sub, 0);
                ALU(Mul, 0);
                ALU(Mla, 0);
                ALU(Mls, 0);
                ALU(Eq, 0);
                ALU(Test, 0);
                ALU(QAdd, 8);
                ALU(QSub, 8);
                ALU(HAdd, 6);
                ALU(RHAdd, 6);
                ALU(HSub, 6);
                ALU(Ge, 6);
                ALU(Gt, 6);
                ALU(Max, 6);
                ALU(Min, 6);
                ALU(Abd, 6);
                ALU(Aba, 6);
                ALU(Shl, 8);
                ALU(RShl, 8);
                ALU(QShl, 8);
                ALU(QRShl, 8);
#undef ALU
#define SIMPLE(name)                                                                                                   \
    case name: Vector(OFFSET(name), q, payload, result); return
                SIMPLE(And);
                SIMPLE(Bic);
                SIMPLE(Orr);
                SIMPLE(Orn);
                SIMPLE(Eor);
                SIMPLE(Bsl);
                SIMPLE(BitInsert);
                SIMPLE(Bif);
                SIMPLE(FAdd);
                SIMPLE(FSub);
                SIMPLE(FMul);
                SIMPLE(FMla);
                SIMPLE(FMls);
                SIMPLE(FMax);
                SIMPLE(FMin);
                SIMPLE(FAbd);
                SIMPLE(FEq);
                SIMPLE(FGe);
                SIMPLE(FGt);
                SIMPLE(FACge);
                SIMPLE(FACgt);
                SIMPLE(FAbs);
                SIMPLE(FNeg);
                SIMPLE(FRecpe);
                SIMPLE(FRsqrte);
#undef SIMPLE
            case Sra:
                if (f.bits == 64) break;
                Vector(f.u ? OFFSET(USRA) : OFFSET(SSRA), 56 * q + f.bits - 8 + f.shift - 1, m | (f.d << 19));
                return;
            case QShrN:
                if (f.round) break;
                Vector(f.u ? OFFSET(UQSHRN) : OFFSET(SQSHRN), f.bits - 8 + f.shift - 1, m | (f.d << 19));
                return;
            case Dup: Vector(OFFSET(Dup), shape, (m + f.shift * f.bits / 8) | (f.d << 19), result); return;
            case Imm:
                if ((f.immediate & 255) || std::uint32_t(f.immediate) != (f.immediate >> 32)) break;
                Vector(OFFSET(Imm), q, std::uint32_t(f.immediate) | (FA_CTX_VFP / 8 + f.d));
                return;
            default: break;
            }
#undef OFFSET
        Emit(OpId::SLOW, 0, 0, 0);
    }

    void EmitExtension(const Instruction& insn) {
        const auto w = insn.word, rn = Bits(w, 19, 16), rd = Bits(w, 15, 12), rm = w & 15;
        switch (insn.cls) {
        case Class::NeonData: EmitNeon(w); return;
        case Class::NeonDuplicate: {
            const bool q = Bit(w, 21);
            const unsigned d = rn + 16 * Bit(w, 7);
            const unsigned size = Bit(w, 22) ? 0 : Bit(w, 5) ? 1 : 2;
            Vector(offsetof(VectorHandlers, DupCore), (2 * size + q) * 16 + rd, FA_CTX_VFP + 8 * d, (q ? 64 : 32) + d);
            return;
        }
        case Class::NeonMemory: {
            NeonTransfer t{};
            if (!DecodeNeonTransfer(w, t)) break;
            const unsigned payload = (FA_CTX_VFP / 8 + t.d) | ((t.alignment - 1) << 8);
            if (t.single) {
                if (t.structures != 1 || t.replicate || t.bytes != 4) break;
                Vector(Bit(w, 21) ? offsetof(VectorHandlers, LoadWord) : offsetof(VectorHandlers, StoreWord), rn,
                       FA_CTX_VFP + 8 * t.d + 4 * t.lane);
            } else if (t.structures == 1) {
                Vector(Bit(w, 21) ? offsetof(VectorHandlers, Load) : offsetof(VectorHandlers, Store),
                       (t.registers - 1) * 16 + rn, payload);
            } else {
                if (t.stride != t.registers) break;
                Emit(OpId::MOV, T, rn, 0);
                const auto group = t.registers == 2 ? 3 : t.structures - 2;
                Vector(Bit(w, 21) ? offsetof(VectorHandlers, InterLoad) : offsetof(VectorHandlers, InterStore),
                       group * 3 + Bits(w, 7, 6), payload);
            }
            if (rm == 13)
                Emit(OpId::ADDI, rn, rn, 0, t.Size());
            else if (rm != 15)
                Emit(OpId::ADD, rn, rn, rm);
            return;
        }
        case Class::ThreadPointer: Emit(OpId::TLS, rd, 0, 0); return;
        case Class::Barrier: {
            const auto op = Bits(w, 7, 4);
            Emit(op == 1 ? OpId::CLREX : op == 4 ? OpId::DSB : op == 5 ? OpId::DMB : OpId::ISB, 0, 0, 0);
            return;
        }
        case Class::Exclusive:
            if (Bits(w, 22, 21) != 0) break;
            if (Bit(w, 20))
                Emit(OpId::LDREX, rd, rn, 0, insn.imm);
            else {
                Emit(OpId::STREX, rm, rn, 0, insn.imm);
                Emit(OpId::MOV, rd, T, 0);
            }
            return;
        default: break;
        }
        Emit(OpId::SLOW, 0, 0, 0);
    }

    void EmitInstruction(const Instruction& insn) {
        const unsigned condition = Condition(insn);
        if (insn.cls == Class::Nop) return;
        if (insn.cls >= Class::Exclusive && insn.cls <= Class::NeonMemory && kernel_.fused) {
            const auto skip = condition < 14 ? BeginSkip(condition) : 0;
            EmitExtension(insn);
            if (condition < 14) EndSkip(skip);
            return;
        }
        if (insn.cls == Class::Slow || (insn.cls >= Class::Exclusive && insn.cls <= Class::NeonMemory)) {
            Emit(OpId::SLOW, 0, 0, 0);
            return;
        }
        if (IsVfp(insn.cls) && !kernel_.fused) {
            const bool memory = IsTransfer(insn.cls) || insn.cls == Class::VfpControl;
            Emit(memory ? OpId::SLOW : OpId::HELPER, 0, 0, 0, memory ? 0 : insn.word);
            return;
        }
        if (insn.cls == Class::Helper) {  // tests its own condition
            Emit(OpId::HELPER, 0, 0, 0, insn.word);
            return;
        }
        const bool conditional = condition < 14;
        if (IsVfp(insn.cls)) {  // unconditional ones never get here
            const std::uint32_t skip = BeginSkip(condition);
            group_condition_ = condition;
            EmitVfpRun(ordinal_ + 1);
            --ordinal_;
            group_condition_ = 14;
            EndSkip(skip);
            return;
        }
        if (insn.cls == Class::Branch) {
            const bool call = Bit(insn.word, 24);
            if (conditional && !call) {
                EmitConditionalBranch(condition, insn.target);
                return;
            }
            const std::uint32_t skip = conditional ? BeginSkip(condition) : 0;
            if (call && !insn.dead_link) Emit(OpId::MOVI, 14, 0, 0, insn.next);
            if (conditional || insn.flow == Flow::Leave) EmitJump(insn.target);
            if (conditional) EndSkip(skip);
            return;
        }
        if (insn.cls == Class::CompareBranch) {
            const std::uint32_t op = Emit(Bit(insn.word, 20) ? OpId::CBNZ : OpId::CBZ, Bits(insn.word, 19, 16), 0, 0);
            EmitCountSlot();
            pending_[pending_count_++] = {op, insn.target};
            return;
        }
        if (conditional && insn.cls == Class::DataProcessing) {
            const DataFields f(insn.word);
            if (!f.s && f.rd != 15) {  // compute, then select: no branch
                EmitConditionalData(insn, condition);
                return;
            }
        }
        const std::uint32_t skip = conditional ? BeginSkip(condition) : 0;
        EmitBody(insn);
        if (conditional) EndSkip(skip);
    }

    std::uint32_t BeginSkip(unsigned condition) {
        skip_published_ = published_;
        skip_literal_ = literal_base_;
        skip_environment_ = environment_;
        return Emit(OpId::SKIP, condition, 0, 0);
    }

    void EndSkip(std::uint32_t skip) {
        SetImmediate(skip, (next_ - skip - 1) * 8);
        merge_barrier_ = next_;
        published_ &= skip_published_;
        if (literal_base_ != skip_literal_) literal_base_ = kNoLiteral;
        environment_ = environment_ && skip_environment_;
        vfp_result_ = kNoResult;
    }

    static constexpr OpId Plus(OpId base, OpId id, OpId from) {
        return Plus(base, static_cast<unsigned>(id) - static_cast<unsigned>(from));
    }

    static constexpr OpId Plus(OpId base, unsigned distance) {
        return static_cast<OpId>(static_cast<unsigned>(base) + distance);
    }

    bool StartsVfp(std::uint32_t limit) const {
        return ordinal_ < limit && kernel_.fused && IsVfp(instructions_[ordinal_].cls) &&
               Condition(instructions_[ordinal_]) == 14;
    }

    // Emits all VFP instructions up to the first other one.
    void EmitVfpRun(std::uint32_t limit) {
        while (StartsVfp(limit)) {
            const Instruction& insn = instructions_[ordinal_];
            VfpElement element;
            if (EncodeVfp(insn, element)) {
                EmitVfpGroups(limit);
                continue;
            }
            const Class cls = insn.cls;
            const std::uint32_t word = insn.word;
            const std::uint32_t first = ordinal_;
            const bool load = Bit(word, 20);
            const unsigned rt = Bits(word, 15, 12);
            if (cls != Class::VfpData && cls != Class::VfpCompare && cls != Class::VfpFlags) vfp_result_ = kNoResult;
            switch (cls) {
            case Class::VfpData: EmitVfpData(word); break;
            case Class::VfpCompare: EmitVfpCompare(word, limit); break;
            case Class::VfpMove: EmitVfpMove(word, limit); break;
            case Class::VfpMovePair: {
                const std::uint32_t m = VfpIndex(VfpWord(Bits(word, 3, 0), Bit(word, 5), Bit(word, 8)), false);
                Emit(load ? OpId::VGET2 : OpId::VPUT2, rt, Bits(word, 19, 16), 0, m | (m + 1) << 8);
                break;
            }
            case Class::VfpFlags: Emit(OpId::VFLAGS, 0, 0, 0); break;
            case Class::VfpControl: Emit(load ? OpId::VMRS : OpId::VMSR, rt, 0, 0); break;
            case Class::VfpMultiple: EmitVfpMultiple(insn); break;
            default: Emit(OpId::SLOW, 0, 0, 0); break;
            }
            info_[next_ - 1].last = true;
            ++ordinal_;
            for (std::uint32_t i = first; i < ordinal_; ++i)
                Unpublish(instructions_[i]);
        }
    }

    static bool EncodeVfp(const Instruction& insn, VfpElement& element) {
        const std::uint32_t word = insn.word;
        element = {.wide = Bit(word, 8)};
        if (insn.cls == Class::VfpSingle) {
            const std::uint32_t offset = Bit(word, 23) ? insn.imm : 0U - insn.imm;
            element.type = Bit(word, 20) ? VfpType::Load : VfpType::Store;
            element.base = static_cast<std::uint8_t>(Bits(word, 19, 16));
            if (element.base == 15 && element.type == VfpType::Store) return false;
            element.address = insn.pc_operand + offset;
            const unsigned d = VfpWord(Bits(word, 15, 12), Bit(word, 22), element.wide);
            element.payload = VfpIndex(d, element.wide) << 24 |
                              (element.base == 15 ? FA_CTX_LITERAL_BASE / 4U << 16
                                                  : std::uint32_t{element.base} << 16 | (offset & 0xFFFF));
            return true;
        }
        if (insn.cls != Class::VfpData) return false;
        const VfpFields f = DecodeVfpData(word);
        switch (f.op) {
        case VfpOp::Add: element.type = VfpType::Add; break;
        case VfpOp::Sub: element.type = VfpType::Sub; break;
        case VfpOp::Mul: element.type = VfpType::Mul; break;
        case VfpOp::Mla: element.type = VfpType::Mla; break;
        case VfpOp::Mls: element.type = VfpType::Mls; break;
        default: return false;
        }
        element.payload = VfpPayload(VfpIndex(f.d, f.wide), VfpIndex(f.n, f.wide), VfpIndex(f.m, f.wide));
        return true;
    }

    static constexpr std::uint32_t VfpPayload(std::uint32_t d, std::uint32_t n, std::uint32_t m) {
        return n | m << 8 | d << 24;
    }

    bool LiteralReaches(std::uint32_t address) const {
        const auto distance = static_cast<std::int64_t>(static_cast<std::int32_t>(address - literal_base_));
        return literal_base_ != kNoLiteral && distance >= -0x8000 && distance < 0x8000;
    }

    // Can a group handler do it without further preparation?
    bool VfpReady(const VfpElement& element) const {
        return element.base == VfpElement::kNoBase ||
               (element.base == 15 ? LiteralReaches(element.address) : Bit(published_, element.base));
    }

    // Compact traces have an op for every element.
    void EmitVfpElements(std::uint32_t limit) {
        VfpElement element;
        while (StartsVfp(limit) && EncodeVfp(instructions_[ordinal_], element)) {
            const std::uint32_t d = element.payload >> 24;
            if (element.base == 15) {
                Emit(element.wide ? OpId::D_LOAD_A : OpId::S_LOAD_A, d, 0, 0, element.address);
            } else {
                const bool same = vfp_result_ != kNoResult && (vfp_result_ >> 8 != 0) == element.wide;
                const VfpType type = same ? Forwarded(element.type, element.payload, vfp_result_ & 0xFF) : element.type;
                Emit(Plus(element.wide ? OpId::D_LOAD : OpId::S_LOAD, static_cast<unsigned>(type)), 0, 0, 0,
                     element.payload);
            }
            info_[next_ - 1].last = true;
            vfp_result_ = VfpResult(d, element.wide);
            ++ordinal_;
        }
    }

    void EmitVfpGroups(std::uint32_t limit) {
        if (compact_) {
            EmitVfpElements(limit);
            return;
        }
        VfpElement elements[kMaxTraceInstructions];
        unsigned total = 0;
        const std::uint32_t start = ordinal_;
        while (StartsVfp(limit) && EncodeVfp(instructions_[ordinal_], elements[total]) &&
               elements[total].wide == elements[0].wide) {
            ++total;
            ++ordinal_;
        }
        const bool wide = elements[0].wide;
        const unsigned depth = wide ? FA_VFP_DEPTH_D : FA_VFP_DEPTH_S;
        ordinal_ = start;
        for (unsigned i = 0; i < total;) {
            const VfpElement& first = elements[i];
            if (first.base == 15 && !LiteralReaches(first.address)) {
                literal_base_ = first.address;
                Emit(wide ? OpId::VLITERAL_D : OpId::VLITERAL_S, 0, 0, 0, literal_base_);
                EmitVfpGroup(elements + i++, 1, depth);
                continue;
            }
            if (first.base < 15 && !VfpReady(first)) {
                EmitVfpTransfer(first);
                ++i;
                continue;
            }
            // A transfer whose base is not published could be done on its own and publish it, but in the middle of a
            // group it is better to do that before.
            unsigned count = std::min(depth, total - i);
            std::uint8_t bases[2];
            unsigned base_count = 0;
            for (unsigned k = 1; k < count; ++k) {
                const VfpElement& element = elements[i + k];
                if (VfpReady(element)) continue;
                if (element.base == 15 || base_count == 2 || k + 1 == count) {
                    count = k;
                    break;
                }
                bases[base_count++] = element.base;
                published_ |= 1U << element.base;
            }
            if (base_count == 1) Emit(OpId::PUBLISH, bases[0], 0, 0);
            if (base_count == 2) Emit(OpId::PUBLISH2, bases[0], bases[1], 0);
            if (count == 1 && first.base < 15) {
                EmitVfpTransfer(first);
            } else {
                EmitVfpGroup(elements + i, count, depth);
            }
            i += count;
        }
        ordinal_ = start + total;
    }

    static constexpr std::uint32_t VfpResult(std::uint32_t index, bool wide) { return index | (wide ? 1U << 8 : 0); }

    // With the core register itself.
    void EmitVfpTransfer(const VfpElement& element) {
        const OpId id = element.type == VfpType::Load ? OpId::VLD_S : OpId::VST_S;
        Emit(Plus(id, element.wide ? 1 : 0), element.base, 0, 0, element.payload);
        info_[next_ - 1].last = true;
        published_ |= 1U << element.base;
        vfp_result_ = VfpResult(element.payload >> 24, element.wide);
        ++ordinal_;
    }

    // Every op does the rest of the group, for the case that the one before it faults.
    void EmitVfpGroup(const VfpElement* elements, unsigned count, unsigned depth) {
        VfpType types[FA_VFP_DEPTH_S + FA_VFP_DEPTH_D];
        for (unsigned i = 0; i < count; ++i) {
            const VfpElement& element = elements[i];
            const bool same = vfp_result_ != kNoResult && (vfp_result_ >> 8 != 0) == element.wide;
            types[i] = same ? Forwarded(element.type, element.payload, vfp_result_ & 0xFF) : element.type;
            vfp_result_ = VfpResult(element.payload >> 24, element.wide);
        }
        const bool prepared = environment_;
        for (unsigned i = 0; i < count; ++i) {
            const VfpElement& element = elements[i];
            std::uint32_t payload = element.payload;
            if (element.base == 15) payload |= (element.address - literal_base_) & 0xFFFF;
            const std::uint32_t shape = VfpShapeIndex(types + i, count - i, depth);
            const bool calculates = std::any_of(elements + i, elements + count, [](const VfpElement& rest) {
                return rest.type != VfpType::Load && rest.type != VfpType::Store;
            });
            Emit(MicroOp{.id = element.wide ? OpId::VGROUP_D : OpId::VGROUP_S,
                         .a = static_cast<std::uint8_t>(shape),
                         .b = static_cast<std::uint8_t>(shape >> 8),
                         .imm = payload,
                         .prepared = prepared && calculates});
            environment_ = environment_ || calculates;
            info_[next_ - 1].last = true;
            ++ordinal_;
        }
    }

    void EmitVfpData(std::uint32_t word) {
        const std::uint32_t result = std::exchange(vfp_result_, kNoResult);
        const VfpFields f = DecodeVfpData(word);
        const bool wide = f.wide;
        const auto same = [&](OpId id) {  // all operands have the size of the operation
            Emit(Plus(id, wide ? 1 : 0), 0, 0, 0,
                 VfpPayload(VfpIndex(f.d, wide), VfpIndex(f.n, wide), VfpIndex(f.m, wide)));
            vfp_result_ = VfpResult(VfpIndex(f.d, wide), wide);
        };
        const auto unary = [&](OpId id, bool to_wide, bool from_wide) {
            if (id >= OpId::VSQRT_S && result == VfpResult(VfpIndex(f.m, from_wide), from_wide)) {
                id = Plus(OpId::VSQRT_S_0, id, OpId::VSQRT_S);
            }
            Emit(id, 0, 0, 0, VfpPayload(VfpIndex(f.d, to_wide), 0, VfpIndex(f.m, from_wide)));
            const bool to_core = f.op == VfpOp::ToInt && from_wide;  // converted in a core register
            if (!to_core) vfp_result_ = VfpResult(VfpIndex(f.d, to_wide), to_wide);
        };
        const unsigned kind = (wide ? 2 : 0) + (f.is_signed ? 0 : 1);
        switch (f.op) {
        case VfpOp::Nmul: same(OpId::VNMUL_S); return;
        case VfpOp::Nmla: same(OpId::VNMLA_S); return;
        case VfpOp::Nmls: same(OpId::VNMLS_S); return;
        case VfpOp::Div: same(OpId::VDIV_S); return;
        case VfpOp::Sqrt: unary(Plus(OpId::VSQRT_S, wide ? 1 : 0), wide, wide); return;
        case VfpOp::Move: unary(Plus(OpId::VMOV_S, wide ? 1 : 0), wide, wide); return;
        case VfpOp::Abs: unary(Plus(OpId::VABS_S, wide ? 1 : 0), wide, wide); return;
        case VfpOp::Neg: unary(Plus(OpId::VNEG_S, wide ? 1 : 0), wide, wide); return;
        case VfpOp::Immediate:
            Emit(wide ? OpId::VIMM_D : OpId::VIMM_S, 0, 0, 0, f.immediate | VfpIndex(f.d, wide));
            return;
        case VfpOp::ToDouble: unary(OpId::VCVT_DS, true, false); return;
        case VfpOp::ToSingle: unary(OpId::VCVT_SD, false, true); return;
        case VfpOp::FromInt: unary(Plus(OpId::VCVT_S_S32, kind), wide, false); return;
        case VfpOp::ToInt:
            if (!f.option) break;
            unary(Plus(OpId::VCVT_S32_S, kind), false, wide);
            return;
        default: break;
        }
        Emit(OpId::HELPER, 0, 0, 0, word);
    }

    void EmitVfpCompare(std::uint32_t word, std::uint32_t limit) {
        const VfpFields f = DecodeVfpData(word);
        const std::uint32_t zero = FA_CTX_VFP_ZERO / (f.wide ? 8U : 4U);
        const std::uint32_t m = f.op == VfpOp::CompareZero ? zero : VfpIndex(f.m, f.wide);
        const unsigned variant = (f.wide ? 2U : 0U) + (f.option ? 1U : 0U);
        const std::uint32_t next = ordinal_ + 1;
        const bool fetched =
            next < limit && instructions_[next].cls == Class::VfpFlags && Condition(instructions_[next]) == 14;
        const std::uint32_t n = VfpIndex(f.d, f.wide);
        unsigned in_v0 = 0;  // the first operand, or the second
        if (fetched) in_v0 = vfp_result_ == VfpResult(n, f.wide) ? 1 : vfp_result_ == VfpResult(m, f.wide) ? 2 : 0;
        Emit(Plus(fetched ? OpId::VCMPF_S : OpId::VCMP_S, variant + 4 * in_v0), 0, 0, 0, VfpPayload(0, n, m));
        if (fetched) ++ordinal_;
    }

    // Two in a row share an op.
    void EmitVfpMove(std::uint32_t word, std::uint32_t limit) {
        const bool load = Bit(word, 20);
        const unsigned rt = Bits(word, 15, 12);
        const std::uint32_t index = VfpIndex(VfpMoveWord(word), false);
        if (const std::uint32_t next = ordinal_ + 1; next < limit) {
            const Instruction& second = instructions_[next];
            const unsigned other = Bits(second.word, 15, 12);
            if (second.cls == Class::VfpMove && Condition(second) == 14 && Bit(second.word, 20) == load) {
                const std::uint32_t both = index | VfpIndex(VfpMoveWord(second.word), false) << 8;
                Emit(load ? OpId::VGET2 : OpId::VPUT2, rt, other, 0, both);
                ++ordinal_;
                return;
            }
        }
        Emit(load ? OpId::VGET : OpId::VPUT, rt, 0, 0, index);
    }

    void EmitVfpMultiple(const Instruction& insn) {
        const std::uint32_t word = insn.word;
        const bool up = Bit(word, 23);
        const bool load = Bit(word, 20);
        const bool wide = Bit(word, 8);
        const bool writeback = Bit(word, 21);
        const unsigned rn = Bits(word, 19, 16);
        const unsigned count = Bits(word, 7, 0) & (wide ? ~1U : ~0U);
        const std::uint32_t size = insn.imm;  // FLDMX and FSTMX skip a word
        if (rn == 15 || count == 0) {
            Emit(OpId::SLOW, 0, 0, 0);
            return;
        }
        const bool commit = writeback && !(load && !up);  // nothing after the check can fault
        if (commit) {
            Emit(load ? OpId::GROUP_LDMIA : up ? OpId::GROUP_STMIA : OpId::GROUP_STMDB, rn, 0, 0, size);
        } else {
            Emit(load ? OpId::GROUP_R : OpId::GROUP_W, rn, 0, 0, ((up ? 0 : 0U - size) & 0xFFFF) | (size - 4) << 16);
        }
        const unsigned d = VfpWord(Bits(word, 15, 12), Bit(word, 22), wide);
        Emit(load ? OpId::VBLOCK_LD : wide ? OpId::VBLOCK_STD : OpId::VBLOCK_ST, count - 1, 0, 0, VfpIndex(d, false));
        if (writeback && !commit) Emit(OpId::ADDI, rn, rn, 0, 0U - size);
    }

    void EmitBody(const Instruction& insn) {
        const std::uint32_t word = insn.word;
        const unsigned rd = Bits(word, 15, 12);
        const unsigned rn = Bits(word, 19, 16);
        const unsigned rm = Bits(word, 3, 0);
        switch (insn.cls) {
        case Class::DataProcessing: {
            const DataFields f(word);
            const std::uint32_t wanted = f.register_shift ? insn.live_flags : insn.live_flags & FlagWrites(insn);
            if ((f.Compare() && wanted == 0) || insn.flow == Flow::KnownReturn) break;
            EmitData(insn, f, f.Compare() || f.rd == 15 ? T : f.rd);
            if (f.rd == 15 && !f.Compare()) {
                if (insn.Thumb()) Emit(OpId::ORRI, T, T, 0, 1);  // it cannot change the instruction set
                EmitIndirect(insn, T);
            }
            break;
        }
        case Class::MoveWide: {
            const std::uint32_t imm = (rn << 12) | Bits(word, 11, 0);
            if (!Bit(word, 22)) {
                Emit(OpId::MOVI, rd, 0, 0, imm);
            } else if (next_ - 1 > header_ && next_ != merge_barrier_ && last_movw_ == next_ - 1 &&
                       last_movw_register_ == rd) {
                SetImmediate(last_movw_, last_movw_value_ | (imm << 16));
                info_[last_movw_] = InstructionInfo(ordinal_);
                info_[last_movw_].last = true;
                return;
            } else if (kernel_.fused) {
                Emit(OpId::MOVT, rd, 0, 0, imm);
                return;
            } else {
                Emit(OpId::ANDI, rd, rd, 0, 0xFFFF);
                Emit(OpId::ORRI, rd, rd, 0, imm << 16);
                return;
            }
            last_movw_ = next_ - 1;
            last_movw_register_ = rd;
            last_movw_value_ = imm;
            break;
        }
        case Class::Multiply: {
            const unsigned dest = rn;
            const unsigned rs = Bits(word, 11, 8);
            const unsigned op = Bits(word, 24, 21);
            if (op == 0) {
                Emit(OpId::MUL, dest, rm, rs);
            } else if (kernel_.fused && op == 1 && rd == dest) {
                Emit(OpId::MLA_ACC, dest, rm, rs);
            } else {
                Emit(OpId::MUL, T, rm, rs);
                Emit(op == 1 ? OpId::ADD : OpId::SUB, dest, rd, T);
            }
            if (Bit(word, 20)) EmitNz(insn, dest);
            break;
        }
        case Class::MultiplyLong: {
            const unsigned op = Bits(word, 24, 21);
            Emit(op >= 6 ? OpId::SMULL : OpId::UMULL, rm, Bits(word, 11, 8), 0);
            Emit((op & 1) != 0 ? OpId::ACCSPLIT : OpId::SPLIT, rd, rn, 0);
            break;
        }
        case Class::Extend: {
            const unsigned op1 = Bits(word, 24, 20);
            const OpId id = op1 == 0x0A ? OpId::SXTB : op1 == 0x0B ? OpId::SXTH : op1 == 0x0E ? OpId::UXTB : OpId::UXTH;
            unsigned source = rm;
            if (const unsigned rotate = Bits(word, 11, 10) * 8; rotate != 0) {
                Emit(OpId::RORI, T, rm, 0, rotate);
                source = T;
            }
            Emit(id, rn == 15 ? rd : T, source, 0);
            if (rn != 15) Emit(OpId::ADD, rd, rn, T);
            break;
        }
        case Class::HalfMultiply: {
            const unsigned op = Bits(word, 22, 21);
            const std::uint32_t second = Bit(word, 6) ? 0U : 16U;
            if (op == 1) {
                Emit(OpId::MULWY, rm, Bits(word, 11, 8), 0, second);
            } else {
                Emit(OpId::MULXY, rm, Bits(word, 11, 8), 0, (Bit(word, 5) ? 0U : 16U) | second << 8);
            }
            if (op == 0 || (op == 1 && !Bit(word, 5))) {
                Emit(OpId::ADDQ, rn, rd, 0);
            } else {
                Emit(OpId::MOV, rn, T, 0);
            }
            break;
        }
        case Class::HighMultiply:
            Emit(OpId::SMULL, rm, Bits(word, 11, 8), 0);
            Emit(OpId::HIGH, rn, 0, 0);
            break;
        case Class::Saturate: {
            const unsigned amount = Bits(word, 11, 7);
            const bool right = Bit(word, 6);
            const unsigned source = right ? rm : EmitShift(T, rm, 0, amount);
            const std::uint32_t shift = !right ? 0 : amount == 0 ? 31 : amount;
            Emit(Bit(word, 22) ? OpId::USAT : OpId::SSAT, rd, source, 0, shift | Bits(word, 20, 16) << 8);
            break;
        }
        case Class::Pack: {
            const unsigned amount = Bits(word, 11, 7);
            if (!Bit(word, 6)) {  // low half of rn, high half of the shifted rm
                Emit(OpId::ANDI, T, EmitShift(T, rm, 0, amount), 0, 0xFFFF0000);
                Emit(OpId::UXTH, rd, rn, 0);
            } else {
                Emit(OpId::UXTH, T, EmitShift(T, rm, 2, amount), 0);
                Emit(OpId::ANDI, rd, rn, 0, 0xFFFF0000);
            }
            Emit(OpId::ORR, rd, rd, T);
            break;
        }
        case Class::Unary: {
            const unsigned op1 = Bits(word, 24, 20);
            const bool first = Bits(word, 7, 5) == 1;
            const OpId id = op1 == 0x16   ? OpId::CLZ
                            : op1 == 0x0B ? (first ? OpId::REV : OpId::REV16)
                                          : (first ? OpId::RBIT : OpId::REVSH);
            Emit(id, rd, rm, 0);
            break;
        }
        case Class::ExtractField: {
            const unsigned width = Bits(word, 20, 16) + 1;
            const unsigned lsb = Bits(word, 11, 7);
            Emit(Bit(word, 22) ? OpId::UBFX : OpId::SBFX, rd, rm, 0, (32 - lsb - width) | ((32 - width) << 8));
            break;
        }
        case Class::InsertField: {
            const unsigned lsb = Bits(word, 11, 7);
            const unsigned width = Bits(word, 20, 16) - lsb + 1;
            const auto mask = static_cast<std::uint32_t>(((std::uint64_t{1} << width) - 1) << lsb);
            if (rm != 15) Emit(OpId::UBFX, T, rm, 0, (32 - width) | ((32 - width - lsb) << 8));
            Emit(OpId::ANDI, rd, rd, 0, ~mask);
            if (rm != 15) Emit(OpId::ORR, rd, rd, T);
            break;
        }
        case Class::Single: EmitSingle(insn); break;
        case Class::SingleExtra: EmitExtra(insn); break;
        case Class::Dual: {
            const std::uint32_t offset = Bit(word, 23) ? insn.imm : 0U - insn.imm;
            const unsigned second = Bits(word, 11, 8);
            const bool load = Bits(word, 6, 5) == 2;
            const bool indexed = Bit(word, 24);
            const bool writeback = !indexed || Bit(word, 21);
            const OpId group = load ? OpId::GROUP_R : OpId::GROUP_W;
            if (Bit(word, 22)) {
                if (rn == 15) Emit(OpId::MOVI, T, 0, 0, insn.pc_operand);
                Emit(group, rn, 0, 0, (indexed ? offset & 0xFFFF : 0) | (4U << 16));
                if (rd == second) {  // only Thumb has that, only for stores, and STP takes different registers
                    Emit(OpId::STR1, rd, 0, 0);
                    Emit(OpId::STR1, rd, 0, 0);
                } else {
                    Emit(load ? OpId::LDP : OpId::STP, rd, second, 0);
                }
                if (writeback) Emit(OpId::ADDI, rn, rn, 0, offset);
                break;
            }
            if (writeback && (rm == rd || rm == second)) {  // the writeback would read a loaded register
                Emit(OpId::SLOW, 0, 0, 0);
                break;
            }
            if (indexed) Emit(Bit(word, 23) ? OpId::ADD : OpId::SUB, T, rn, rm);
            Emit(group, indexed ? T : rn, 0, 0, 4U << 16);
            Emit(load ? OpId::LDP : OpId::STP, rd, second, 0);
            if (writeback) Emit(Bit(word, 23) ? OpId::ADD : OpId::SUB, rn, rn, rm);
            break;
        }
        case Class::Multiple: EmitMultiple(insn); break;
        case Class::BranchRegister:
            if (Bits(word, 7, 4) == 3) {
                if (rm == 14) Emit(OpId::MOV, T, rm, 0);
                Emit(OpId::MOVI, 14, 0, 0, insn.next);
                EmitIndirect(insn, rm == 14 ? T : rm);
            } else {
                EmitIndirect(insn, rm);
            }
            break;
        case Class::TableBranch: {
            const bool half = Bit(word, 20);
            if (rn == 15 && kernel_.fused) {
                Emit(half ? OpId::TBH : OpId::TBB, rm, 0, 0, insn.pc_operand);
                EmitCountSlot();
                break;
            }
            unsigned base = rn;
            if (rn == 15) {
                Emit(OpId::MOVI, T, 0, 0, insn.pc_operand);
                base = T;
            }
            Emit(OpId::ADDSH, base, rm, 0, half ? 1 : 0);
            Emit(half ? OpId::LDRH_I : OpId::LDRB_I, T, T, 0);
            Emit(OpId::LSLI, T, T, 0, 1);
            Emit(OpId::ADDI, T, T, 0, insn.pc_operand | 1);
            EmitIndirect(insn, T);
            break;
        }
        default: assert(false); break;
        }
    }

    // Shifts rm by an immediate into `dest`; returns the register holding the value.
    unsigned EmitShift(unsigned dest, unsigned rm, unsigned type, unsigned amount) {
        switch (type) {
        case 0:
            if (amount == 0) return rm;
            Emit(OpId::LSLI, dest, rm, 0, amount);
            break;
        case 1:
            if (amount == 0) {
                Emit(OpId::MOVI, dest, 0, 0, 0);
            } else {
                Emit(OpId::LSRI, dest, rm, 0, amount);
            }
            break;
        case 2: Emit(OpId::ASRI, dest, rm, 0, amount == 0 ? 31 : amount); break;
        default:
            if (amount == 0) {
                Emit(OpId::RRX, dest, rm, 0);
            } else {
                Emit(OpId::RORI, dest, rm, 0, amount);
            }
            break;
        }
        return dest;
    }

    Operand EmitOperand(const Instruction& insn, const DataFields& f, unsigned shift_dest) {
        if (f.immediate) return {true, insn.inverted ? ~insn.imm : insn.imm};
        if (f.register_shift) {
            constexpr OpId kShifts[] = {OpId::LSLR, OpId::LSRR, OpId::ASRR, OpId::RORR};
            Emit(kShifts[f.shift_type], f.rm, Bits(insn.word, 11, 8), 0);
            return {false, T};
        }
        if (f.rm == 15) return {true, insn.pc_operand};
        const unsigned shifted = EmitShift(shift_dest, f.rm, f.shift_type, f.shift_amount);
        if (!insn.inverted) return {false, shifted};
        Emit(OpId::MVN, T, shifted, 0);
        return {false, T};
    }

    // C = shifter carry-out, emitted before the operands are overwritten.
    void EmitShifterCarry(const Instruction& insn, const DataFields& f) {
        if ((insn.live_flags & kFlagC) == 0) return;
        if (f.immediate) {
            if (Bits(insn.word, 11, 8) != 0) Emit(OpId::SETCI, 0, 0, 0, insn.imm >> 31);
            return;
        }
        if (f.PlainRegister() || f.register_shift) return;
        const unsigned amount = f.shift_amount == 0 ? 32 : f.shift_amount;
        Emit(OpId::SETC, f.rm, 0, 0, f.shift_type == 0 ? 32 - amount : amount - 1);
    }

    void EmitNz(const Instruction& insn, unsigned reg) {
        if ((insn.live_flags & kFlagNZ) == 0) return;
        Emit((insn.live_flags & (kFlagC | kFlagV)) != 0 ? OpId::NZ : OpId::NZ0, reg, 0, 0);
    }

    void EmitMove(unsigned dest, const Operand& operand) {
        if (operand.immediate) {
            Emit(OpId::MOVI, dest, 0, 0, operand.value);
        } else if (operand.value != dest) {
            Emit(OpId::MOV, dest, operand.value, 0);
        }
    }

    // rd = rn op (rm shifted by a constant) as one op, for the shapes compilers emit most.
    bool EmitFusedShift(const Instruction& insn, const DataFields& f, unsigned dest) {
        if (!kernel_.fused || insn.inverted || f.s || f.immediate || f.register_shift || f.shift_amount == 0 ||
            f.rn == 15)
            return false;
        OpId id;
        if (f.opcode == 4 && f.shift_type == 0) {
            id = OpId::ADD_LSL;
        } else if (f.opcode == 12 && f.shift_type == 0) {
            id = OpId::ORR_LSL;
        } else if (f.opcode == 12 && f.shift_type == 1) {
            id = OpId::ORR_LSR;
        } else if (f.opcode == 1 && f.shift_type == 1) {
            id = OpId::EOR_LSR;
        } else {
            return false;
        }
        Emit(id, dest, f.rn, f.rm, f.shift_amount);
        return true;
    }

    void EmitData(const Instruction& insn, const DataFields& f, unsigned dest) {
        if (EmitFusedShift(insn, f, dest)) return;
        const bool logical_flags = f.s && f.Logical();
        if (kernel_.fused && logical_flags && f.opcode == 13 && !f.immediate && !f.register_shift &&
            f.shift_type != 3 && !f.PlainRegister() && (insn.live_flags & kFlagC) != 0) {
            constexpr OpId kShifts[] = {OpId::LSLSI, OpId::LSRSI, OpId::ASRSI};
            Emit(kShifts[f.shift_type], dest, f.rm, 0, f.shift_amount == 0 ? 32 : f.shift_amount);
            return;
        }
        if (logical_flags && f.register_shift && (insn.live_flags & kFlagC) != 0) {
            Emit(OpId::HELPER, 0, 0, 0, insn.word);  // the carry depends on the amount
            return;
        }
        if (logical_flags) EmitShifterCarry(insn, f);
        const Operand m = EmitOperand(insn, f, f.opcode == 13 ? dest : T);
        const std::uint32_t v = m.value;
        const unsigned n = f.rn;
        if (f.UsesRn() && n == 15) {
            const std::uint32_t base = insn.pc_operand;
            if (m.immediate) {
                Emit(OpId::MOVI, dest, 0, 0, f.opcode == 4 ? base + v : base - v);
            } else {
                Emit(OpId::ADDI, dest, v, 0, base);
            }
            return;
        }
        switch (f.opcode) {
        case 8:  // TST
            if (m.immediate) {
                const bool keep = (insn.live_flags & (kFlagC | kFlagV)) != 0;
                Emit(keep ? OpId::TSTI : OpId::TSTI0, n, 0, 0, v);
                return;
            }
            [[fallthrough]];
        case 0: m.immediate ? Emit(OpId::ANDI, dest, n, 0, v) : Emit(OpId::AND, dest, n, v); break;
        case 1:
        case 9: m.immediate ? Emit(OpId::EORI, dest, n, 0, v) : Emit(OpId::EOR, dest, n, v); break;
        case 2:
            if (!f.s) {
                m.immediate ? Emit(OpId::ADDI, dest, n, 0, 0U - v) : Emit(OpId::SUB, dest, n, v);
                break;
            }
            [[fallthrough]];
        case 10: m.immediate ? Emit(OpId::SUBSI, dest, n, 0, v) : Emit(OpId::SUBS, dest, n, v); break;
        case 3:
            if (m.immediate) {
                Emit(f.s ? OpId::RSBSI : OpId::RSBI, dest, n, 0, v);
            } else {
                Emit(f.s ? OpId::SUBS : OpId::SUB, dest, v, n);
            }
            break;
        case 4:
            if (!f.s) {
                m.immediate ? Emit(OpId::ADDI, dest, n, 0, v) : Emit(OpId::ADD, dest, n, v);
                break;
            }
            [[fallthrough]];
        case 11: m.immediate ? Emit(OpId::ADDSI, dest, n, 0, v) : Emit(OpId::ADDS, dest, n, v); break;
        case 5:
            EmitMove(T, m);
            Emit(f.s ? OpId::ADCS : OpId::ADC, dest, n, 0);
            break;
        case 6:
            EmitMove(T, m);
            Emit(f.s ? OpId::SBCS : OpId::SBC, dest, n, 0);
            break;
        case 7:
            EmitMove(T, m);
            Emit(f.s ? OpId::RSCS : OpId::RSC, dest, n, 0);
            break;
        case 12: m.immediate ? Emit(OpId::ORRI, dest, n, 0, v) : Emit(OpId::ORR, dest, n, v); break;
        case 13: EmitMove(dest, m); break;
        case 14: m.immediate ? Emit(OpId::ANDI, dest, n, 0, ~v) : Emit(OpId::BIC, dest, n, v); break;
        default:
            if (m.immediate) {
                Emit(OpId::MOVI, dest, 0, 0, ~v);
            } else {
                Emit(OpId::MVN, dest, v, 0);
            }
            break;
        }
        if (logical_flags) EmitNz(insn, dest);
    }

    void EmitConditionalData(const Instruction& insn, unsigned condition) {
        const DataFields f(insn.word);
        if (f.opcode == 13 || f.opcode == 15) {
            const Operand m = EmitOperand(insn, f, T);
            if (m.immediate) {
                Emit(OpId::CSELI, f.rd, condition, 0, f.opcode == 13 ? m.value : ~m.value);
                return;
            }
            unsigned source = m.value;
            if (f.opcode == 15) {
                Emit(OpId::MVN, T, source, 0);
                source = T;
            }
            Emit(OpId::MOVCC, f.rd, condition, source);
            return;
        }
        EmitData(insn, f, T);
        Emit(OpId::MOVCC, f.rd, condition, T);
    }

    // LSL or LSR of an index by an immediate, as the 64-bit rotation that the indexed transfers apply.
    static constexpr std::uint32_t IndexRotation(unsigned type, unsigned amount) {
        return type == 0 ? (64 - amount) & 63 : amount == 0 ? 32 : amount;
    }

    // rt <-> [rn + (rm rotated)]. A load that replaces its index also does the shift that made the index, which Thumb
    // code needs an instruction for. Should the load not complete, the slow path catches up on the shift.
    void EmitIndexed(OpId id, unsigned rt, unsigned rn, unsigned rm, std::uint32_t rotation) {
        const MicroOp* const p = FusionCandidate();
        if (p != nullptr && id != OpId::STR_R && rt != T && rotation == 0 && p->a == rt && p->b != T && rn != rm &&
            (rn == rt || rm == rt) && (p->id == OpId::LSLI || p->id == OpId::LSRI)) {
            Retract();
            const OpInfo& shift = info_[next_];
            absorbed_.push_back({.op = next_, .pc = shift.pc, .insn = shift.insn, .it = shift.it});
            const std::uint32_t op =
                Emit(id, rt, rn == rt ? rm : rn, p->b, IndexRotation(p->id == OpId::LSLI ? 0 : 1, p->imm));
            info_[op].absorbs = true;
            info_[op].last = true;
            return;
        }
        Emit(id, rt, rn, rm, rotation);
    }

    void EmitSingle(const Instruction& insn) {
        const std::uint32_t word = insn.word;
        const bool p = Bit(word, 24);
        const bool u = Bit(word, 23);
        const bool byte = Bit(word, 22);
        const bool w = Bit(word, 21);
        const bool load = Bit(word, 20);
        const unsigned rn = Bits(word, 19, 16);
        const unsigned rt = Bits(word, 15, 12);  // 15 is T: loads of pc land there
        const unsigned kind = (load ? 0U : 2U) + (byte ? 1U : 0U);
        constexpr OpId kImmediate[] = {OpId::LDR_I, OpId::LDRB_I, OpId::STR_I, OpId::STRB_I};
        constexpr OpId kRegister[] = {OpId::LDR_R, OpId::LDRB_R, OpId::STR_R};
        constexpr OpId kPost[] = {OpId::LDR_POST, OpId::LDRB_POST, OpId::STR_POST, OpId::STRB_POST};
        constexpr OpId kPre[] = {OpId::LDR_PRE, OpId::LDRB_PRE, OpId::STR_PRE, OpId::STRB_PRE};
        if (!Bit(word, 25)) {
            const std::uint32_t offset = u ? insn.imm : 0U - insn.imm;
            if (rn == 15 && kernel_.fused && kind == 0) {
                Emit(OpId::LDR_A, rt, 0, 0, insn.pc_operand + offset);
            } else if (rn == 15) {
                Emit(OpId::MOVI, T, 0, 0, insn.pc_operand + offset);
                Emit(kImmediate[kind], rt, T, 0);
            } else {
                Emit((!p ? kPost : w ? kPre : kImmediate)[kind], rt, rn, 0, offset);
            }
        } else {
            const unsigned rm = Bits(word, 3, 0);
            const unsigned type = Bits(word, 6, 5);
            const unsigned amount = Bits(word, 11, 7);
            if (rn == 15) {
                const unsigned index = EmitShift(T, rm, type, amount);
                Emit(OpId::ADDI, T, index, 0, insn.pc_operand);
                Emit(kImmediate[kind], rt, T, 0);
            } else if (p && !w && u && kind != 3) {
                if (type <= 1) {
                    EmitIndexed(kRegister[kind], rt, rn, rm, IndexRotation(type, amount));
                } else {
                    EmitShift(T, rm, type, amount);
                    Emit(kRegister[kind], rt, rn, T, 0);
                }
            } else {
                EmitGeneralAddress(p, u, w, rn, rm, type, amount, kImmediate[kind], rt);
            }
        }
        if (rt == 15) EmitIndirect(insn, T);
    }

    void EmitGeneralAddress(bool p, bool u, bool w, unsigned rn, unsigned rm, unsigned type, unsigned amount,
                            OpId transfer, unsigned rt) {
        if (p) {
            if (type == 0) {
                Emit(u ? OpId::ADDSH : OpId::SUBSH, rn, rm, 0, amount);
            } else {
                EmitShift(T, rm, type, amount);
                Emit(u ? OpId::ADDSH : OpId::SUBSH, rn, T, 0, 0);
            }
            if (rt == 15 && w) {
                // T is needed twice: move the base first, which is safe because nothing after it can fault
                // without re-executing the whole instruction from unmodified registers.
                Emit(OpId::SLOW, 0, 0, 0);
                return;
            }
            Emit(transfer, rt, T, 0);
            if (w) Emit(OpId::MOV, rn, T, 0);
            return;
        }
        if (rt == 15) {
            Emit(OpId::SLOW, 0, 0, 0);
            return;
        }
        const unsigned offset = EmitShift(T, rm, type, amount);
        if (offset != T) Emit(OpId::MOV, T, offset, 0);
        Emit(transfer, rt, rn, 0);
        Emit(u ? OpId::ADD : OpId::SUB, rn, rn, T);
    }

    void EmitExtra(const Instruction& insn) {
        const std::uint32_t word = insn.word;
        const bool p = Bit(word, 24);
        const bool u = Bit(word, 23);
        const bool w = Bit(word, 21);
        const unsigned rn = Bits(word, 19, 16);
        const unsigned rt = Bits(word, 15, 12);
        const unsigned rm = Bits(word, 3, 0);
        const unsigned kind = Bits(word, 6, 5);
        const OpId transfer = !Bit(word, 20) ? OpId::STRH_I
                              : kind == 1    ? OpId::LDRH_I
                              : kind == 2    ? OpId::LDRSB_I
                                             : OpId::LDRSH_I;
        if (!Bit(word, 22)) {
            if (rn == 15) {
                Emit(OpId::ADDI, T, rm, 0, insn.pc_operand);
                Emit(transfer, rt, T, 0);
                return;
            }
            if (kernel_.fused && p && u && !w && transfer == OpId::LDRH_I) {
                EmitIndexed(OpId::LDRH_R, rt, rn, rm, IndexRotation(0, Bits(word, 11, 8)));
                return;
            }
            EmitGeneralAddress(p, u, w, rn, rm, 0, Bits(word, 11, 8), transfer, rt);
            return;
        }
        const std::uint32_t offset = u ? insn.imm : 0U - insn.imm;
        if (rn == 15) {
            Emit(OpId::MOVI, T, 0, 0, insn.pc_operand + offset);
            Emit(transfer, rt, T, 0);
            return;
        }
        Emit(transfer, rt, rn, 0, p ? offset : 0);
        if (!p || w) Emit(OpId::ADDI, rn, rn, 0, offset);
    }

    void EmitMultiple(const Instruction& insn) {
        const std::uint32_t word = insn.word;
        const bool p = Bit(word, 24);
        const bool u = Bit(word, 23);
        const bool load = Bit(word, 20);
        const unsigned rn = Bits(word, 19, 16);
        const std::uint32_t list = Bits(word, 15, 0);
        const auto size = static_cast<std::uint32_t>(std::popcount(list)) * 4;
        const std::uint32_t offset = u ? (p ? 4U : 0U) : (p ? 0U : 4U) - size;
        bool writeback = Bit(word, 21);
        bool fused_pair = false;
        if (kernel_.fused && writeback && !Bit(list, rn) && (load ? u && !p : u != p)) {
            // Nothing after the group check can fault, so the check may commit the base.
            const std::uint32_t general = list & 0x7FFF;
            fused_pair = rn == 13 && std::popcount(general) >= 2 && (load || !u);
            if (fused_pair) {
                const auto first = static_cast<unsigned>(std::countr_zero(general));
                const auto second = static_cast<unsigned>(std::countr_zero(general & (general - 1)));
                Emit(load ? OpId::POP2 : OpId::PUSH2, first, second, 0, size);
            } else
                Emit(load ? OpId::GROUP_LDMIA : u ? OpId::GROUP_STMIA : OpId::GROUP_STMDB, rn, 0, 0, size);
            writeback = false;
        } else {
            Emit(load ? OpId::GROUP_R : OpId::GROUP_W, rn, 0, 0, (offset & 0xFFFF) | ((size - 4) << 16));
        }
        unsigned held = 16;
        unsigned skipped = fused_pair ? 2 : 0;
        for (unsigned i = 0; i < 15; ++i) {
            if (!Bit(list, i)) continue;
            if (skipped != 0) {
                --skipped;
                continue;
            }
            if (held == 16) {
                held = i;
                continue;
            }
            Emit(load ? OpId::LDP : OpId::STP, held, i, 0);
            held = 16;
        }
        if (held != 16) Emit(load ? OpId::LDR1 : OpId::STR1, held, 0, 0);
        const bool pc = load && Bit(list, 15);
        if (pc) Emit(OpId::LDR1, T, 0, 0);
        if (writeback) Emit(OpId::ADDI, rn, rn, 0, u ? size : 0U - size);
        if (pc) EmitIndirect(insn, T);
    }

    const InstructionSource& memory_;
    const Kernel& kernel_;
    std::uint64_t* ops_;
    OpInfo* info_;
    std::vector<FlagRecipe>& recipes_;
    std::vector<Absorbed>& absorbed_;
    std::vector<CompactOp>& packs_;  // the ops of a compact trace
    std::uint32_t header_;
    std::uint32_t next_;
    // Both hold at the current op on every path to it.
    std::uint32_t published_;  // core registers whose value is in Context as well
    std::uint32_t literal_base_ = kNoLiteral;
    std::uint32_t skip_published_ = 0;  // at the last BeginSkip
    std::uint32_t skip_literal_ = kNoLiteral;
    bool skip_environment_ = false;
    bool environment_ = false;              // an op on every path here has made sure of the floating-point environment
    std::uint32_t vfp_result_ = kNoResult;  // VfpResult of the register that v0 has the value of
    bool in_call_ = false;                  // between CALL and RETURN
    MicroOp last_op_{};
    bool compact_;
    std::uint32_t ordinal_ = 0;
    std::uint32_t count_ = 0;
    unsigned group_condition_ = 14;  // already tested by a SKIP around the current instruction
    bool fall_through_ = false;
    std::uint32_t resume_pc_ = 0;
    std::uint32_t merge_barrier_ = 0;
    std::uint32_t last_movw_ = 0;
    unsigned last_movw_register_ = 0;
    std::uint32_t last_movw_value_ = 0;
    std::uint32_t pending_count_ = 0;
    Instruction instructions_[kMaxTraceInstructions];
    Pending pending_[kMaxTraceInstructions + 1];
};

}  // namespace

Translator::Translator(const InstructionSource& memory, const Kernel& kernel, std::uint32_t capacity, CpuStats& stats)
    : memory_(memory), kernel_(kernel), stats_(stats), capacity_(std::max(capacity, kMaxTraceSlots * 4)),
      // Only published slots are read. calloc can eagerly dirty the entire cache
      // on Apple hosts, including CPUs that only run a few short callbacks.
      arena_(static_cast<std::uint64_t*>(std::malloc((kJumpCacheSize + capacity_) * sizeof(std::uint64_t)))),
      ops_(nullptr), info_(static_cast<OpInfo*>(std::malloc(capacity_ * sizeof(OpInfo)))) {
    static_assert(sizeof(JumpEntry) == sizeof(std::uint64_t));
    static_assert(std::is_trivially_copyable_v<OpInfo> && std::is_trivially_destructible_v<OpInfo>);
    if (arena_ == nullptr || info_ == nullptr) throw std::bad_alloc();
    ops_ = arena_.get() + kJumpCacheSize;
}

// Makes room for one trace; returns whether that flushed the arena.
bool Translator::Reserve() {
    constexpr std::uint32_t kMaxNodes = kMaxTraceInstructions * 2;
    const bool index_full = index_.Size() + kMaxNodes > capacity_;        // only for code that jumps all over the place
    if (capacity_ - used_ > kMaxTraceSlots && !index_full) return false;  // a trace and its record slot
    Flush();
    return true;
}

// Builds one form of a trace whose first instruction is known to be fetchable.
void Translator::Build(std::uint32_t pc, Trace& trace, bool compact) {
    TraceBuilder builder(memory_, kernel_, ops_, info_.get(), recipes_, absorbed_, packs_, used_, compact);
    const std::uint32_t count = builder.Build(pc, recent_forms_);
    const Form form{.header = used_, .end = builder.End()};
    builder.AddTo(index_);
    stats_.traces += 1;
    stats_.translated_instructions += count;
    stats_.translated_ops += form.end - form.header - 1;
    used_ = form.end;
    if (builder.Compact())
        trace.compact = form;
    else
        trace.specialised = form;
}

bool Translator::FindOrTranslate(std::uint32_t pc, std::uint32_t& entry, bool& flushed) {
    flushed = false;
    if (const auto found = traces_.find(pc); found != traces_.end()) {
        entry = found->second.entry;
        return true;
    }
    if (std::uint32_t raw = 0; !memory_.Fetch(pc, raw)) return false;
    flushed = Reserve();
    Trace trace;
    Build(pc, trace, kernel_.fused);
    trace.entry = trace.compact.header == kNone ? trace.specialised.header * 8 : trace.compact.header * 8 | 1;
    entry = trace.entry;
    traces_.emplace(pc, trace);
    return true;
}

void Translator::SetDistance(std::uint32_t branch, std::uint32_t entry) noexcept {
    const auto distance = static_cast<std::uint32_t>(static_cast<std::int64_t>(entry) - std::int64_t{branch} * 8);
    std::uint64_t& slot = ops_[branch + 1];
    slot = (slot & 0xFFFFFFFFU) | (std::uint64_t{distance} << 32);
}

// A linked stub never runs, so its op slot is free for the rest of the list: the previous stub below, the target above.
void Translator::Link(std::uint32_t stub) noexcept {
    const std::uint32_t target = info_[stub].pc;
    Trace& trace = traces_.find(target)->second;
    if (trace.incoming != kNone) ops_[trace.incoming] = (ops_[trace.incoming] & ~std::uint64_t{kNone}) | stub;
    info_[stub].pc = trace.incoming;
    info_[stub].linked = true;
    ops_[stub] = std::uint64_t{target} << 32 | kNone;
    trace.incoming = stub;
    SetDistance(info_[stub].insn, trace.entry);
}

// Takes the branch of a trace that will not run again out of its target's list.
void Translator::Unlink(std::uint32_t stub) noexcept {
    const auto previous = static_cast<std::uint32_t>(ops_[stub]);
    const std::uint32_t next = info_[stub].pc;
    if (previous != kNone) {
        info_[previous].pc = next;
    } else {
        traces_.find(static_cast<std::uint32_t>(ops_[stub] >> 32))->second.incoming = next;
    }
    if (next != kNone) ops_[next] = (ops_[next] & ~std::uint64_t{kNone}) | previous;
}

void Translator::Remove(std::unordered_map<std::uint32_t, Trace>::iterator position) {
    Trace& trace = position->second;
    for (const Form& form : {trace.compact, trace.specialised}) {
        if (form.header == kNone) continue;
        for (std::uint32_t stub = form.end - 1; info_[stub].link; --stub) {
            if (info_[stub].linked) Unlink(stub);
        }
    }
    for (std::uint32_t stub = trace.incoming; stub != kNone;) {
        OpInfo& info = info_[stub];
        SetDistance(info.insn, (stub - 1) * 8);
        ops_[stub] = kernel_.encode({.id = OpId::LINK});
        info.linked = false;
        stub = std::exchange(info.pc, position->first);
    }
    removed_.push_back(position->first);
    traces_.erase(position);
}

const std::vector<std::uint32_t>& Translator::Invalidate(std::uint64_t start, std::uint64_t end) {
    removed_.clear();
    index_.Take(start, end, [this](std::uint32_t header) {
        const auto found = traces_.find(info_[header].pc);
        if (found == traces_.end()) return;
        // The trace may have been removed and translated again since.
        if (found->second.compact.header == header || found->second.specialised.header == header) Remove(found);
    });
    if (!removed_.empty() && traces_.empty()) Flush();  // nothing to lose
    return removed_;
}

void Translator::Redirect(Trace& trace, std::uint32_t entry) noexcept {
    trace.entry = entry;
    for (std::uint32_t stub = trace.incoming; stub != kNone; stub = info_[stub].pc)
        SetDistance(info_[stub].insn, entry);
}

std::uint32_t Translator::Sample(std::uint32_t pc, bool& flushed) {
    flushed = false;
    ++samples_;
    if (samples_ % kSampleWindow == 0) Review();
    const auto found = traces_.find(pc);
    if (found == traces_.end()) return 0;
    Trace& trace = found->second;
    if (trace.compact.header == kNone) return 0;
    if (trace.profile == nullptr) trace.profile = &profiles_[Signature(trace.compact)];
    Profile& profile = *trace.profile;
    if (profile.sampled == 0 || profile.sampled / kSampleWindow != samples_ / kSampleWindow)
        distinct_ += trace.compact.end - trace.compact.header;
    profile.share = Share(profile) + kSample;
    profile.sampled = samples_;
    if ((trace.entry & 1) == 0 || profile.share < PromotionShare()) return 0;
    if (trace.specialised.header == kNone) {
        flushed = Reserve();
        if (flushed) return 0;
        Build(pc, trace, false);
    }
    stats_.promotions += 1;
    promoted_.push_back(trace.specialised.header);
    Redirect(trace, trace.specialised.header * 8);
    return trace.entry;
}

// The share for a specialised form. The larger the working set, the less of it fits the host's branch prediction.
std::uint32_t Translator::PromotionShare() const noexcept {
    if (std::max(working_set_, distinct_) <= kSmallWorkingSet) return kSample;
    return kSample + std::min(std::max(working_set_, distinct_), 8 * kSample);
}

// The ops without their data, up to the stubs, which change when they are linked.
std::uint64_t Translator::Signature(const Form& compact) const noexcept {
    std::uint64_t hash = 0;
    for (std::uint32_t i = compact.header + 1; i < compact.end && !info_[i].link; ++i) {
        hash = (hash ^ (ops_[i] & 0xFFFFFFFFU)) * 0x9E3779B97F4A7C15U;
        hash ^= hash >> 29;
    }
    return hash;
}

std::uint32_t Translator::Share(const Profile& profile) const noexcept {
    const std::uint32_t age = samples_ - profile.sampled;
    const std::uint32_t share = profile.share >> std::min(age / kSampleWindow, 31U);
    return share - share * (age % kSampleWindow) / (kSampleWindow * 2);
}

void Translator::Review() {
    const auto recent = std::exchange(distinct_, 0U);
    working_set_ = working_set_ == ~0U ? recent : (working_set_ + recent) / 2;
    const std::uint32_t demotion = PromotionShare() / 4;
    std::erase_if(promoted_, [this, demotion](std::uint32_t header) {
        // Invalidation can replace the trace at this pc with one that has no compact form.
        const auto pc = info_[header].pc;
        const auto found = traces_.find(pc);
        if (found == traces_.end() || found->second.specialised.header != header) return true;
        Trace& trace = found->second;
        // In a small working set even rarely visited paths benefit from keeping
        // registers live across branches. Age out the whole profile together.
        if (working_set_ <= kSmallWorkingSet && samples_ - trace.profile->sampled < 64 * kSampleWindow) return false;
        if (Share(*trace.profile) >= demotion) return false;
        stats_.demotions += 1;
        Redirect(trace, trace.compact.header * 8 | 1);
        demoted_.push_back(pc);
        return true;
    });
}

Decoded Translator::AbsorbedBy(std::uint32_t op) const {
    const auto found = std::lower_bound(absorbed_.begin(), absorbed_.end(), op,
                                        [](const Absorbed& a, std::uint32_t value) { return a.op < value; });
    return Decode(found->pc, found->insn, found->it);
}

void Translator::RecoverFlags(std::uint32_t op, const std::uint32_t* registers, std::uint32_t& nzcv) const {
    const OpInfo& info = info_[op];
    if (!info.stale) return;
    auto recipe = std::upper_bound(recipes_.begin(), recipes_.end(), op,
                                   [](std::uint32_t value, const FlagRecipe& r) { return value < r.header; });
    do {
        --recipe;
    } while (recipe->ordinal != info.ordinal);
    for (const FlagSource& source : recipe->sources) {
        if (source.flags == 0) continue;
        Context context{};
        std::copy(registers, registers + 15, context.regs);
        const DataFields f(source.word);
        const std::uint32_t mask = (source.flags & kFlagNZ ? 3U << 30 : 0) | (source.flags & kFlagC ? 1U << 29 : 0) |
                                   (source.flags & kFlagV ? 1U << 28 : 0);
        if (source.restore == FlagSource::Restore::Result) {
            const unsigned rd = source.cls == Class::Multiply ? f.rn : f.rd;
            const std::uint32_t value = registers[rd];
            context.nzcv = (value & 1U << 31) | (value == 0 ? 1U << 30 : 0);
        } else {
            const std::uint32_t result = registers[f.rd];
            const std::uint32_t second = f.immediate ? source.imm : registers[f.rm];
            if (source.restore == FlagSource::Restore::First) {
                context.regs[f.rn] = f.opcode == 4   ? result - second
                                     : f.opcode == 2 ? result + second
                                                     : second - result;
            } else if (source.restore == FlagSource::Restore::Second) {
                context.regs[f.rm] = f.opcode == 4 ? result - registers[f.rn] : registers[f.rn] - result;
            }
            (void)ReferenceStep(
                context, nullptr,
                {.word = source.word, .imm = source.imm, .cls = source.cls, .inverted = source.inverted});
        }
        nzcv = (nzcv & ~mask) | (context.nzcv & mask);
    }
}

void Translator::Flush() noexcept {
    used_ = 0;
    recipes_.clear();
    absorbed_.clear();
    traces_.clear();
    profiles_.clear();
    recent_forms_.fill(0);
    promoted_.clear();
    index_.Clear();
    ++stats_.flushes;
}

}  // namespace fastarm
