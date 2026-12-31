#include "trace.h"

#include "context.h"
#include "reference.h"

#include <algorithm>
#include <bit>

namespace fastarm {
namespace {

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

bool InTrace(const Trace& trace, std::uint32_t pc) {
    for (std::uint32_t i = 0; i < trace.count; ++i) {
        if (trace.instructions[i].pc == pc) return true;
    }
    return false;
}

bool IsReturn(std::uint32_t word, Class cls) {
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

bool WritesPc(std::uint32_t word, Class cls) {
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
bool FitsItBlock(const Trace& trace, const InstructionSource& memory, const Decoded& insn) {
    const std::uint32_t size = 4 - static_cast<std::uint32_t>(std::countr_zero(insn.it & 15U));
    if (trace.count + 1 + size > kMaxTraceInstructions) return false;
    std::uint32_t pc = insn.next;
    for (std::uint32_t i = 0; i < size; ++i) {
        std::uint32_t raw = 0;
        if (!memory.Fetch(pc, raw)) return false;
        pc += raw >> 16 != 0 ? 4 : 2;
    }
    return true;
}

}  // namespace

bool Collect(Trace& trace, const InstructionSource& memory, std::uint32_t pc) {
    std::uint32_t raw = 0;
    std::uint32_t it = 0;
    bool lr_known = false;
    std::uint32_t lr_value = 0;
    std::uint32_t returns[kMaxTraceInstructions];
    std::uint32_t return_count = 0;
    const auto stop_at = [&trace](std::uint32_t address) {
        trace.fall_through = true;
        trace.resume_pc = address;
    };
    while (true) {
        if (trace.count == kMaxTraceInstructions || !memory.Fetch(pc, raw)) {
            stop_at(pc);
            return trace.count != 0;
        }
        Instruction insn{Decode(pc, raw, it)};
        insn.cls = Classify(insn);
        insn.raw = raw;
        insn.it_state = static_cast<std::uint8_t>(it);
        const bool always = insn.word >> 28 == 14;
        std::uint32_t following = insn.next;
        bool ends = false;
        if (it == 0 && insn.it != 0 && !FitsItBlock(trace, memory, insn)) {
            stop_at(trace.count != 0 ? pc : insn.next);
            if (trace.count != 0) return true;
            insn.cls = Class::Slow;  // leaves the trace with the ITSTATE set
            ends = true;
        } else if (insn.cls == Class::Branch) {
            insn.target = insn.imm;
            if (!always) {
                insn.flow = Flow::SideExit;
            } else if (insn.target == pc || InTrace(trace, insn.target)) {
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
        trace.instructions[trace.count++] = insn;
        if (ends) return true;
        pc = following;
    }
}

void FindDeadLinks(Trace& trace) {
    constexpr std::uint32_t kLinkRegister = 1U << 14;
    bool overwritten = false;
    for (std::uint32_t i = trace.count; i-- > 0;) {
        Instruction& insn = trace.instructions[i];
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
void AnalyzeFlags(Trace& trace, void* data, FlagRecipe& (*add_recipe)(void*)) {
    static constexpr std::uint8_t kFlags[] = {kFlagNZ, kFlagC, kFlagV};
    std::uint8_t recoverable[kMaxTraceInstructions];
    std::uint8_t setters[kMaxTraceInstructions][3];
    std::uint32_t needs[] = {kImpossible, kImpossible, kImpossible};
    std::uint8_t setter[3] = {};
    for (std::uint32_t i = 0; i < trace.count; ++i) {
        const Instruction& insn = trace.instructions[i];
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
    for (std::uint32_t i = trace.count; i-- > 0;) {
        Instruction& insn = trace.instructions[i];
        insn.live_flags = live;
        const FlagEffects effects = EffectsOf(insn, recoverable[i]);
        live = static_cast<std::uint8_t>((live & ~effects.writes) | effects.reads);
        if (IsTransfer(insn.cls) || insn.flow == Flow::Return) {
            insn.stale_flags = static_cast<std::uint8_t>(kFlagAll & ~live);
        }
    }
    for (std::uint32_t i = 0; i < trace.count; ++i) {
        const std::uint8_t stale = trace.instructions[i].stale_flags;
        if (stale == 0) continue;
        FlagRecipe& recipe = add_recipe(data);
        recipe.ordinal = i;
        for (unsigned f = 0; f < 3; ++f) {
            if ((stale & kFlags[f]) != 0)
                recipe.sources[f] = OriginOf(trace.instructions[setters[i][f]], kFlags[f]).source;
        }
    }
}

void RecoverFlags(const FlagRecipe& recipe, const std::uint32_t* registers, std::uint32_t& nzcv) {
    for (const FlagSource& source : recipe.sources) {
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

}  // namespace fastarm
