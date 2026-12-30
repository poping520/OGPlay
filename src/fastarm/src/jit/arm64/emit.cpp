#include "code.h"

#include <oaknut/oaknut.hpp>

#include <algorithm>
#include <array>

namespace fastarm::jit {
namespace {
using namespace oaknut;
using namespace oaknut::util;

// w0-w14 = r0-r14 (always zero extended), NZCV = guest NZCV. w15 also carries indirect targets.
// x19 = Context, x20/x21 = read/write tables, x22 = remaining budget, x23 = jump table,
// x24 = execution base. x15-x17, x25-x26 are scratch. x18 is reserved, x30 identifies a cold site.
constexpr auto Flags = SystemReg::NZCV;

struct Emitter : VectorCodeGenerator {
    Emitter(Block& block, const Trace& trace, Stubs stubs, std::uint32_t start)
        : VectorCodeGenerator(block.words), block(block), trace(trace), stubs(stubs), start(start) {}

    std::uint32_t Here() const { return start + offset(); }

    std::ptrdiff_t To(std::uint32_t destination) const { return std::ptrdiff_t(destination) - Here(); }

    void Leave(Site site) {
        site.offset = Here();
        block.sites.push_back(site);
        BL(To(stubs.leave));
    }

    void Link(std::uint32_t target) {
        if (target == trace.instructions[0].pc)
            B(To(start));
        else
            Leave({Exit::Link, 0, target, 0});
    }

    // Register shifts use the low byte, not the low five bits. Leave carry in bit zero of w25
    // when requested. No flag-setting operation here: ADC/SBC still need the original carry.
    void VariableShift(const DataFields& f, WReg rs, bool carry) {
        const WReg m(f.rm);
        UXTB(W16, rs);
        Label done, small;
        if (carry) CSET(W25, CS);
        MOV(W17, m);
        CBZ(W16, done);
        if (f.shift_type == 3) {
            ROR(W17, m, W16);
            if (carry) LSR(W25, W17, 31);
        } else {
            LSR(W15, W16, 5);
            CBZ(W15, small);
            if (f.shift_type == 2) {
                ASR(W17, m, 31);
                if (carry) MOV(W25, W17);
            } else {
                MOV(W17, WZR);
                if (carry) {
                    MOV(W25, WZR);
                    SUB(W16, W16, 32);
                    CBNZ(W16, done);
                    LSR(W25, m, f.shift_type == 0 ? 0 : 31);
                }
            }
            B(done);
            l(small);
            if (f.shift_type == 0) {
                LSL(W17, m, W16);
                if (carry) {
                    NEG(W16, W16);
                    LSR(W25, m, W16);
                }
            } else {
                if (f.shift_type == 1)
                    LSR(W17, m, W16);
                else
                    ASR(W17, m, W16);
                if (carry) {
                    SUB(W16, W16, 1);
                    LSR(W25, m, W16);
                }
            }
        }
        l(done);
    }

    void Shift(WReg d, WReg m, unsigned type, unsigned amount) {
        if (type == 3 && !amount) {
            CSET(W17, CS);
            EXTR(d, W17, m, 1);
        } else if (type == 0) {
            LSL(d, m, amount);
        } else if (type == 1) {
            if (amount)
                LSR(d, m, amount);
            else
                MOV(d, WZR);
        } else if (type == 2) {
            ASR(d, m, amount ? amount : 31);
        } else {
            ROR(d, m, amount);
        }
    }

    // Unlike A32 logical operations, A64 TST clears C and V. Merge only live bits.
    void LogicalFlags(WReg result, unsigned live, bool carry) {
        const bool nz = live & kFlagNZ;
        const bool preserve = (live & kFlagV) || (!carry && (live & kFlagC));
        if (!nz && !carry) return;
        if (preserve || !nz) MRS(X26, Flags);
        if (nz) {
            TST(result, result);
            if (!preserve && !carry) return;
            MRS(X16, Flags);
            if (preserve) BFXIL(W16, W26, 0, 30);
        } else {
            MOV(W16, W26);
        }
        if (carry) BFI(W16, W25, 29, 1);
        MSR(Flags, X16);
    }

    void Data(const Instruction& insn, WReg d) {
        const DataFields f(insn.word);
        const auto live = f.s ? insn.live_flags : 0;
        if (f.Compare() && !live) return;
        const bool carry = f.Logical() && (live & kFlagC) && ((FlagWrites(insn) & kFlagC) || f.register_shift);
        const WReg n(f.rn == 15 ? 26 : f.rn);
        WReg m(f.rm == 15 ? 17 : f.rm);
        if (f.UsesRn() && f.rn == 15) MOV(n, insn.pc_operand);
        unsigned amount = 0;
        AddSubShift shift = AddSubShift::LSL;
        const bool add = f.opcode == 4 || f.opcode == 11;
        const bool sub = f.opcode == 2 || f.opcode == 10;
        if (f.immediate) {
            if ((add || sub) && AddSubImm::is_valid(insn.imm)) {
                if (add) {
                    if (live)
                        ADDS(d, n, insn.imm);
                    else
                        ADD(d, n, insn.imm);
                } else {
                    if (live)
                        SUBS(d, n, insn.imm);
                    else
                        SUB(d, n, insn.imm);
                }
                return;
            }
            if (carry) MOV(W25, insn.imm >> 31);
            if (f.Logical() && oaknut::detail::encode_bit_imm(insn.imm) && !insn.inverted) {
                switch (f.opcode) {
                case 0:
                case 8: AND(d, n, insn.imm); break;
                case 1:
                case 9: EOR(d, n, insn.imm); break;
                case 12: ORR(d, n, insn.imm); break;
                case 13: MOV(d, insn.imm); break;
                case 14: AND(d, n, ~insn.imm); break;
                default: MOV(d, ~insn.imm); break;
                }
                LogicalFlags(d, live, carry);
                return;
            }
            m = f.opcode == 13 ? d : W17;
            MOV(m, insn.imm);
        } else if (f.register_shift) {
            VariableShift(f, WReg(Bits(insn.word, 11, 8)), carry);
            m = W17;
        } else if (f.rm == 15) {
            MOV(m, insn.pc_operand);
        } else if (!f.PlainRegister()) {
            if (carry) {
                const auto bit = f.shift_type == 0 ? 32 - f.shift_amount : (f.shift_amount - 1) & 31;
                LSR(W25, m, bit);
            }
            // Split a shifted accumulator update so the shift can issue before the accumulator is ready.
            if ((add || sub) && f.shift_type < 3 && f.shift_amount && f.rd != f.rn) {
                shift = static_cast<AddSubShift>(f.shift_type);
                amount = f.shift_amount;
            } else {
                const auto dest = f.opcode == 13 ? d : W17;
                Shift(dest, m, f.shift_type, f.shift_amount);
                m = dest;
            }
        }
        switch (f.opcode) {
        case 0:
        case 8: AND(d, n, m); break;
        case 1:
        case 9: EOR(d, n, m); break;
        case 2:
        case 10:
            if (live)
                SUBS(d, n, m, shift, amount);
            else
                SUB(d, n, m, shift, amount);
            return;
        case 3:
            if (live)
                SUBS(d, m, n);
            else
                SUB(d, m, n);
            return;
        case 4:
        case 11:
            if (live)
                ADDS(d, n, m, shift, amount);
            else
                ADD(d, n, m, shift, amount);
            return;
        case 5:
            if (live)
                ADCS(d, n, m);
            else
                ADC(d, n, m);
            return;
        case 6:
        case 7:
            if (f.opcode == 7) {
                if (live)
                    SBCS(d, m, n);
                else
                    SBC(d, m, n);
            } else if (live)
                SBCS(d, n, m);
            else
                SBC(d, n, m);
            return;
        case 12:
            if (insn.inverted)
                ORN(d, n, m);
            else
                ORR(d, n, m);
            break;
        case 13:
            if (d.index() != m.index()) MOV(d, m);
            break;
        case 14: BIC(d, n, m); break;
        default: MVN(d, m); break;
        }
        LogicalFlags(d, live, carry);
    }

    void Memory(const Instruction& insn, Label& slow) {
        const auto w = insn.word;
        const bool extra = insn.cls == Class::SingleExtra;
        const bool pre = Bit(w, 24), up = Bit(w, 23), load = Bit(w, 20);
        const auto rn = Bits(w, 19, 16);
        const WReg base(rn == 15 ? 26 : rn);
        const WReg rt(Bits(w, 15, 12));
        if (rn == 15) MOV(base, insn.pc_operand & ~3U);
        WReg moved = W25;
        if (extra ? !Bit(w, 22) : Bit(w, 25)) {
            WReg index(w & 15);
            unsigned amount = extra ? Bits(w, 11, 8) : Bits(w, 11, 7);
            unsigned type = extra ? 0 : Bits(w, 6, 5);
            if (type == 3 || (type && !amount)) {
                Shift(W17, index, type, amount);
                index = W17;
                type = amount = 0;
            }
            if (up)
                ADD(moved, base, index, static_cast<AddSubShift>(type), amount);
            else
                SUB(moved, base, index, static_cast<AddSubShift>(type), amount);
        } else if (!insn.imm)
            moved = base;
        else if (up)
            ADD(moved, base, insn.imm);
        else
            SUB(moved, base, insn.imm);

        const WReg address = pre ? moved : base;
        const unsigned size = extra ? (Bits(w, 6, 5) == 2 ? 1 : 2) : (Bit(w, 22) ? 1 : 4);
        LSR(W16, address, AddressSpace::kPageBits);
        LDR(X16, load ? X20 : X21, X16, IndexExt::LSL, 3);
        if (size == 4) {
            AND(W17, address, 3);
            CBNZ(W17, slow);
        } else if (size == 2)
            TBNZ(address, 0, slow);
        CBZ(X16, slow);
        const auto index = address.toX();
        if (load) {
            if (size == 4)
                LDR(rt, X16, index);
            else if (size == 2) {
                if (Bit(w, 6))
                    LDRSH(rt, X16, index);
                else
                    LDRH(rt, X16, index);
            } else if (extra)
                LDRSB(rt, X16, index);
            else
                LDRB(rt, X16, index);
        } else if (size == 4)
            STR(rt, X16, index);
        else if (size == 2)
            STRH(rt, X16, index);
        else
            STRB(rt, X16, index);
        if ((!pre || Bit(w, 21)) && moved.index() != base.index()) MOV(base, moved);
    }

    void Other(const Instruction& insn) {
        const auto w = insn.word;
        const WReg n(Bits(w, 19, 16)), d(Bits(w, 15, 12)), m(w & 15);
        if (insn.cls == Class::MoveWide) {
            const auto imm = (Bits(w, 19, 16) << 12) | (w & 0xFFF);
            if (Bit(w, 22))
                MOVK(d, {static_cast<std::uint16_t>(imm), MovImm16Shift::SHL_16});
            else
                MOV(d, imm);
        } else if (insn.cls == Class::Multiply) {
            const WReg s(Bits(w, 11, 8));
            if (Bit(w, 22))
                MSUB(n, m, s, d);
            else if (Bit(w, 21))
                MADD(n, m, s, d);
            else
                MUL(n, m, s);
            if (Bit(w, 20)) LogicalFlags(n, insn.live_flags, false);
        } else {
            const auto rotate = Bits(w, 11, 10) * 8;
            const auto out = n.index() == 15 ? d : W17;
            const unsigned width = Bit(w, 20) ? 16 : 8;
            if (rotate) ROR(W16, m, rotate);
            if (Bit(w, 22))
                UBFX(out, rotate ? W16 : m, 0, width);
            else
                SBFX(out, rotate ? W16 : m, 0, width);
            if (n.index() != 15) ADD(d, n, out);
        }
    }

    Block& block;
    const Trace& trace;
    Stubs stubs;
    std::uint32_t start;
};

// In straight-line ALU runs, defer updates to a shifted accumulator past independent work.
// Never cross an observation point: the original ordinals still identify every exit and fault.
auto Schedule(const Trace& trace) {
    std::array<const Instruction*, kMaxTraceInstructions> order{};
    for (unsigned i = 0; i < trace.count; ++i)
        order[i] = &trace.instructions[i];
    const auto uses = [](const Instruction& insn) {
        return insn.cls == Class::DataProcessing ? UseOf(insn.word, insn.cls) : RegisterUse{};
    };
    for (unsigned i = 1; i + 1 < trace.count; ++i) {
        auto* current = order.data() + i;
        const auto use = uses(**current);
        if (!use.pure) continue;
        const DataFields f((*current)->word);
        if (f.rd != f.rn || f.immediate || f.PlainRegister() || (f.opcode != 2 && f.opcode != 4)) continue;
        const auto independent = [&](const RegisterUse& a, const RegisterUse& b) {
            return b.pure && !(a.writes & (b.reads | b.writes)) && !(a.reads & b.writes);
        };
        if (!independent(use, uses(*current[1]))) continue;
        std::swap(current[0], current[1]);
        // A preceding update of the same accumulator may be independent of all intervening instructions.
        for (auto* prev = current; prev != order.data();) {
            --prev;
            const auto prior = uses(**prev);
            if (!prior.pure) break;
            if (!(prior.writes & use.writes)) continue;
            if (std::all_of(prev + 1, current + 1,
                            [&](const Instruction* insn) { return independent(prior, uses(*insn)); }))
                std::rotate(prev, prev + 1, current + 1);
            break;
        }
        ++i;
    }
    return order;
}

}  // namespace

Block Emit(const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start) {
    const auto order = Schedule(trace);
    Block block;
    block.words.reserve(8 * trace.count + 8);
    Emitter a(block, trace, stubs, start);
    Label budget;

    struct Cold {
        Label label;
        std::uint32_t resume = 0;
    };

    std::array<Cold, kMaxTraceInstructions> cold;
    a.SUB(X22, X22, trace.count);
    a.TBNZ(X22, 63, budget);
    for (unsigned i = 0; i < trace.count; ++i) {
        const auto& insn = *order[i];
        if (insn.flow == Flow::KnownReturn || insn.cls == Class::Nop) continue;
        const auto w = insn.word;
        const auto cond = w >> 28;
        const auto refund = trace.count - i - 1;
        if (insn.cls == Class::Branch && cond < 14 && !Bit(w, 24) && !refund &&
            insn.target == trace.instructions[0].pc) {
            a.B(static_cast<Cond>(cond), a.To(start));
            continue;
        }
        // Predicate a register result with CSEL, avoiding a branch for data-dependent conditions.
        const DataFields fields(w);
        if (cond < 14 && insn.cls == Class::DataProcessing && !fields.s && fields.rd != 15) {
            a.Data(insn, W15);
            const WReg rd(fields.rd);
            a.CSEL(rd, W15, rd, static_cast<Cond>(cond));
            continue;
        }
        Label skip;
        if (cond < 14) a.B(static_cast<Cond>(cond ^ 1), skip);
        bool indirect = insn.flow == Flow::Indirect;
        switch (insn.cls) {
        case Class::Branch:
            if (Bit(w, 24) && !insn.dead_link) a.MOV(W14, insn.next);
            if (insn.flow != Flow::Follow) {
                if (refund) a.ADD(X22, X22, refund);
                a.Link(insn.target);
            }
            break;
        case Class::CompareBranch: {
            const WReg n(Bits(w, 19, 16));
            if (Bit(w, 20))
                a.CBZ(n, skip);
            else
                a.CBNZ(n, skip);
            if (refund) a.ADD(X22, X22, refund);
            a.Link(insn.target);
            break;
        }
        case Class::BranchRegister:
            a.MOV(W15, WReg(w & 15));
            if (Bit(w, 5)) a.MOV(W14, insn.next);
            break;
        case Class::MoveWide:
        case Class::Extend:
        case Class::Multiply: a.Other(insn); break;
        case Class::DataProcessing:
            a.Data(insn, WReg(fields.Compare() ? 15 : fields.rd));
            if (indirect && insn.Thumb()) a.ORR(W15, W15, 1);
            break;
        case Class::Single:
        case Class::SingleExtra:
            a.Memory(insn, cold[i].label);
            cold[i].resume = a.Here();
            break;
        default:
            a.B(cold[i].label);
            cold[i].resume = a.Here();
            indirect = false;  // the reference step redispatches if the PC changes
            break;
        }
        if (indirect) {
            if (refund) a.ADD(X22, X22, refund);
            a.B(a.To(stubs.indirect));
        }
        a.l(skip);
    }
    if (trace.fall_through) a.Link(trace.resume_pc);
    a.l(budget);
    a.Leave({Exit::Budget, 0, trace.instructions[0].pc, trace.count});
    for (unsigned i = 0; i < trace.count; ++i) {
        if (!cold[i].resume) continue;
        a.l(cold[i].label);
        Site site{Exit::Slow, 0, cold[i].resume, trace.count - i, trace.instructions[i]};
        if (site.instruction.stale_flags) {
            site.recipe = recipes.front();
            recipes = recipes.subspan(1);
        }
        a.Leave(site);
    }
    return block;
}

std::uint32_t DirectBranch(std::int32_t distance) {
    std::uint32_t word;
    CodeGenerator(&word).B(distance);
    return word;
}

Stubs EmitStubs(std::vector<std::uint32_t>& words) {
    VectorCodeGenerator a(words);
    Stubs stubs{};
    a.STP(X29, X30, SP, PRE_INDEXED, -80);
    a.MOV(X29, SP);
    for (int i = 0; i < 8; i += 2)
        a.STP(XReg(19 + i), XReg(20 + i), SP, 16 + 8 * i);
    a.MOV(X19, X0);
    a.MOV(X17, X1);
    a.MOV(X24, X2);
    a.MOV(X23, X3);
    a.LDP(X20, X21, X19, FA_CTX_READ_TABLE);
    a.LDR(X22, X19, FA_CTX_BUDGET);
    a.LDR(W16, X19, FA_CTX_NZCV);
    a.MSR(Flags, X16);
    for (int i = 0; i < 14; i += 2)
        a.LDP(WReg(i), WReg(i + 1), X19, i * 4);
    a.LDR(W14, X19, 56);
    a.BR(X17);

    // Same fold as JumpSlot. A single acquire observes a matching tag and offset together.
    stubs.indirect = a.offset();
    Label miss;
    a.EOR(W16, W15, W15, LogShift::LSR, FA_JUMP_CACHE_FOLD);
    a.UBFX(W16, W16, 1, FA_JUMP_CACHE_BITS);
    a.ADD(X16, X23, X16, AddSubShift::LSL, 3);
    a.LDAR(X16, X16);
    a.EOR(W17, W16, W15);
    a.CBNZ(W17, miss);
    a.CBZ(X16, miss);
    a.ADD(X16, X24, X16, AddSubShift::LSR, 32);
    a.BR(X16);
    a.l(miss);
    a.STR(W15, X19, 60);
    a.MOV(X30, XZR);

    stubs.leave = a.offset();
    for (int i = 0; i < 14; i += 2)
        a.STP(WReg(i), WReg(i + 1), X19, i * 4);
    a.STR(W14, X19, 56);
    a.MRS(X16, Flags);
    a.LDR(W17, X19, FA_CTX_NZCV);
    a.BFXIL(W16, W17, 0, 28);
    a.STR(W16, X19, FA_CTX_NZCV);
    a.STR(X22, X19, FA_CTX_BUDGET);
    a.MOV(X0, X30);
    for (int i = 0; i < 8; i += 2)
        a.LDP(XReg(19 + i), XReg(20 + i), SP, 16 + 8 * i);
    a.LDP(X29, X30, SP, POST_INDEXED, 80);
    a.RET();
    return stubs;
}

}  // namespace fastarm::jit
