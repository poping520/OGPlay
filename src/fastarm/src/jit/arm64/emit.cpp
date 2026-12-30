#include "code.h"

#include <oaknut/oaknut.hpp>

#include <array>
#include <bit>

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
        if (f.Compare() && !f.Logical()) d = WZR;
        const bool carry = f.Logical() && (live & kFlagC) && ((FlagWrites(insn) & kFlagC) || f.register_shift);
        const WReg n(f.rn == 15 ? 26 : f.rn);
        WReg m(f.rm == 15 ? 17 : f.rm);
        if (f.UsesRn() && f.rn == 15) MOV(n, insn.pc_operand);
        unsigned amount = 0;
        AddSubShift shift = AddSubShift::LSL;
        LogShift logical_shift = LogShift::LSL;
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
            } else if (f.Logical() && f.UsesRn() && f.shift_amount) {
                logical_shift = static_cast<LogShift>(f.shift_type);
                amount = f.shift_amount;
            } else {
                const auto dest = f.opcode == 13 ? d : W17;
                Shift(dest, m, f.shift_type, f.shift_amount);
                m = dest;
            }
        }
        switch (f.opcode) {
        case 0:
        case 8: AND(d, n, m, logical_shift, amount); break;
        case 1:
        case 9: EOR(d, n, m, logical_shift, amount); break;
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
                ORN(d, n, m, logical_shift, amount);
            else
                ORR(d, n, m, logical_shift, amount);
            break;
        case 13:
            if (d.index() != m.index()) MOV(d, m);
            break;
        case 14: BIC(d, n, m, logical_shift, amount); break;
        default: MVN(d, m); break;
        }
        LogicalFlags(d, live, carry);
    }

    // X16 receives the page bias. The last word's page offset carries into bit 12
    // exactly on a crossing, and adding a multiple of four preserves the alignment bits.
    void CheckPage(WReg address, bool load, unsigned size, Label& slow) {
        LSR(W16, address, AddressSpace::kPageBits);
        LDR(X16, load ? X20 : X21, X16, IndexExt::LSL, 3);
        if (size > 4) {
            AND(W17, address, AddressSpace::kPageSize - 1);
            ADD(W17, W17, size - 4);
            AND(W17, W17, ~(AddressSpace::kPageSize - 4));
            CBNZ(W17, slow);
        } else if (size == 4) {
            AND(W17, address, 3);
            CBNZ(W17, slow);
        } else if (size == 2)
            TBNZ(address, 0, slow);
        CBZ(X16, slow);
    }

    void Pair(bool load, WReg first, WReg second, unsigned offset) {
        if (load)
            LDP(first, second, X16, offset);
        else
            STP(first, second, X16, offset);
    }

    void Multiple(const Instruction& insn, Label& slow) {
        const auto w = insn.word;
        const WReg base(Bits(w, 19, 16));
        const bool pre = Bit(w, 24), up = Bit(w, 23), load = Bit(w, 20);
        auto list = w & 0xFFFF;
        const unsigned size = 4 * std::popcount(list);
        WReg address = base;
        if (up && pre) {
            ADD(W25, base, 4);
            address = W25;
        } else if (!up) {
            SUB(W25, base, pre ? size : size - 4);
            address = W25;
        }
        CheckPage(address, load, size, slow);
        ADD(X16, X16, address.toX());
        // W15 is the destination for a loaded PC, or the PC operand for STM.
        if (!load && Bit(list, 15)) MOV(W15, insn.pc_operand);
        const auto take = [&] {
            const WReg reg(std::countr_zero(list));
            list &= list - 1;
            return reg;
        };
        for (unsigned offset = 0; offset < size; offset += 8) {
            const auto first = take();
            if (list)
                Pair(load, first, take(), offset);
            else if (load)
                LDR(first, X16, offset);
            else
                STR(first, X16, offset);
        }
        if (Bit(w, 21)) {
            if (up)
                ADD(base, base, size);
            else if (pre)
                MOV(base, address);
            else
                SUB(base, base, size);
        }
    }

    void TableBranch(const Instruction& insn, Label& slow) {
        const auto w = insn.word;
        const bool half = Bit(w, 20);
        const auto rn = Bits(w, 19, 16);
        MOV(W26, insn.pc_operand);
        ADD(W25, rn == 15 ? W26 : WReg(rn), WReg(w & 15), AddSubShift::LSL, half ? 1 : 0);
        CheckPage(W25, true, half ? 2 : 1, slow);
        if (half)
            LDRH(W15, X16, X25);
        else
            LDRB(W15, X16, X25);
        ADD(W15, W26, W15, AddSubShift::LSL, 1);
        ORR(W15, W15, 1);
    }

    void Memory(const Instruction& insn, Label& slow) {
        const auto w = insn.word;
        const bool dual = insn.cls == Class::Dual;
        const bool extra = insn.cls == Class::SingleExtra || dual;
        const bool pre = Bit(w, 24), up = Bit(w, 23);
        const bool load = dual ? !Bit(w, 5) : Bit(w, 20);
        const auto rn = Bits(w, 19, 16);
        const WReg base(rn == 15 ? 26 : rn);
        const WReg rt(Bits(w, 15, 12));
        if (rn == 15) MOV(base, insn.pc_operand & ~3U);
        WReg moved = W25;
        if (extra ? !Bit(w, 22) : Bit(w, 25)) {
            WReg index(w & 15);
            unsigned amount = dual ? 0 : extra ? Bits(w, 11, 8) : Bits(w, 11, 7);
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
        const unsigned size = dual ? 8 : extra ? (Bits(w, 6, 5) == 2 ? 1 : 2) : (Bit(w, 22) ? 1 : 4);
        CheckPage(address, load, size, slow);
        const auto index = address.toX();
        if (dual) {
            ADD(X16, X16, index);
            Pair(load, rt, WReg(Bits(w, 11, 8)), 0);
        } else if (load) {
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

    void SetQ() {
        LDR(W16, X19, FA_CTX_NZCV);
        ORR(W16, W16, 1U << 27);
        STR(W16, X19, FA_CTX_NZCV);
    }

    void Saturate(WReg d, WReg m, bool is_unsigned, unsigned bits, bool right, unsigned amount) {
        // ASR #32 and ASR #31 both replicate the sign bit throughout the word.
        const unsigned asr = right ? (amount ? amount : 31) : 0;
        if (asr)
            ASR(d, m, asr);
        else if (amount || d.index() != m.index())
            LSL(d, m, amount);

        // Above the magnitude bits, USAT requires zeros and SSAT requires copies of the sign.
        // After a sufficiently large ASR only negative inputs to USAT can overflow.
        Label done;
        if (bits + asr >= 31) {
            if (!is_unsigned) return;
            TBZ(d, 31, done);
            MOV(d, WZR);
        } else {
            if (!is_unsigned) EOR(W16, d, d, LogShift::ASR, 31);
            LSR(W16, is_unsigned ? d : W16, bits);
            CBZ(W16, done);
            MOV(W16, (1U << bits) - 1);
            if (is_unsigned)
                BIC(d, W16, d, LogShift::ASR, 31);
            else
                EOR(d, W16, d, LogShift::ASR, 31);
        }
        SetQ();
        l(done);
    }

    bool Other(const Instruction& insn) {
        const auto w = insn.word;
        const WReg n(Bits(w, 19, 16)), d(Bits(w, 15, 12)), m(w & 15);
        const WReg s(Bits(w, 11, 8));
        const auto amount = Bits(w, 11, 7);
        switch (insn.cls) {
        case Class::MoveWide: {
            const auto imm = (Bits(w, 19, 16) << 12) | (w & 0xFFF);
            if (Bit(w, 22))
                MOVK(d, {static_cast<std::uint16_t>(imm), MovImm16Shift::SHL_16});
            else
                MOV(d, imm);
            break;
        }
        case Class::Multiply:
            if (Bit(w, 22))
                MSUB(n, m, s, d);
            else if (Bit(w, 21))
                MADD(n, m, s, d);
            else
                MUL(n, m, s);
            if (Bit(w, 20)) LogicalFlags(n, insn.live_flags, false);
            break;
        case Class::MultiplyLong: {
            // Read the entire accumulator before publishing either half, even on operand overlap.
            const bool accumulate = Bit(w, 21);
            if (accumulate) ORR(X16, d.toX(), n.toX(), LogShift::LSL, 32);
            if (Bit(w, 22))
                SMADDL(X16, m, s, accumulate ? X16 : XZR);
            else
                UMADDL(X16, m, s, accumulate ? X16 : XZR);
            MOV(d, W16);
            LSR(n.toX(), X16, 32);
            break;
        }
        case Class::HalfMultiply: {
            const auto op = Bits(w, 22, 21);
            const bool accumulate = op == 0 || (op == 1 && !Bit(w, 5));
            SBFX(W16, s, Bit(w, 6) ? 16 : 0, 16);
            if (op == 1) {
                SMULL(X16, m, W16);
                UBFX(accumulate ? X16 : n.toX(), X16, 16, 32);
            } else {
                SBFX(W17, m, Bit(w, 5) ? 16 : 0, 16);
                MUL(accumulate ? W16 : n, W17, W16);
            }
            if (accumulate) {
                // Q is sticky and lives with the non-NZCV bits in Context.
                Label done;
                MRS(X17, Flags);
                ADDS(n, d, W16);
                B(VC, done);
                SetQ();
                l(done);
                MSR(Flags, X17);
            }
            break;
        }
        case Class::HighMultiply:
            SMULL(X16, m, s);
            LSR(n.toX(), X16, 32);
            break;
        case Class::Unary:
            if (!Bit(w, 26))
                CLZ(d, m);
            else if (Bit(w, 7)) {
                REV16(d, m);
                if (Bit(w, 22)) SXTH(d, d);
            } else if (Bit(w, 22))
                RBIT(d, m);
            else
                REV(d, m);
            break;
        case Class::Saturate: Saturate(d, m, Bit(w, 22), Bits(w, 20, 16), Bit(w, 6), amount); break;
        case Class::Pack:
            if (Bit(w, 6)) {
                ASR(W16, m, amount ? amount : 31);
                if (d.index() != n.index()) MOV(d, n);
                BFXIL(d, W16, 0, 16);
            } else {
                LSL(W16, m, amount);
                BFXIL(W16, n, 0, 16);
                MOV(d, W16);
            }
            break;
        case Class::ExtractField: {
            const auto msb = amount + Bits(w, 20, 16);
            if (Bit(w, 22))
                UBFM(d, m, amount, msb);
            else
                SBFM(d, m, amount, msb);
            break;
        }
        case Class::InsertField: BFM(d, m.index() == 15 ? WZR : m, (32 - amount) & 31, Bits(w, 20, 16) - amount); break;
        case Class::ThreadPointer: LDR(d, X19, FA_CTX_THREAD_POINTER); break;
        case Class::Barrier:
            switch (Bits(w, 7, 4)) {
            case 4: DSB(BarrierOp::ISH); break;
            case 5: DMB(BarrierOp::ISH); break;
            case 6: ISB(); break;
            default: return false;  // CLREX
            }
            break;
        case Class::Extend: {
            const auto rotate = Bits(w, 11, 10) * 8;
            const auto out = n.index() == 15 ? d : W17;
            const unsigned width = Bit(w, 20) ? 16 : 8;
            if (rotate) ROR(W16, m, rotate);
            if (Bit(w, 22))
                UBFX(out, rotate ? W16 : m, 0, width);
            else
                SBFX(out, rotate ? W16 : m, 0, width);
            if (n.index() != 15) ADD(d, n, out);
            break;
        }
        default: return false;
        }
        return true;
    }

    Block& block;
    const Trace& trace;
    Stubs stubs;
    std::uint32_t start;
};

}  // namespace

Block Emit(const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start) {
    Block block;
    block.words.reserve(8 * trace.count + 8);
    Emitter a(block, trace, stubs, start);
    Label budget;

    struct Cold {
        Label label;
        Label guard;
        bool unconditional_step = false;
        std::uint32_t resume = 0;
    };

    std::array<Cold, kMaxTraceInstructions> cold;
    a.SUB(X22, X22, trace.count);
    a.TBNZ(X22, 63, budget);
    for (unsigned i = 0; i < trace.count; ++i) {
        const auto& insn = trace.instructions[i];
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
            const bool move = fields.opcode == 13 && !fields.immediate && fields.PlainRegister() && fields.rm != 15;
            if (!move) a.Data(insn, W15);
            const WReg rd(fields.rd);
            a.CSEL(rd, move ? WReg(fields.rm) : W15, rd, static_cast<Cond>(cond));
            continue;
        }
        Label skip;
        if (cond < 14) a.B(static_cast<Cond>(cond ^ 1), skip);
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
        case Class::DataProcessing:
            a.Data(insn, WReg(fields.Compare() ? 15 : fields.rd));
            if (insn.flow != Flow::Next && insn.Thumb()) a.ORR(W15, W15, 1);
            break;
        case Class::Multiple:
            a.Multiple(insn, cold[i].label);
            cold[i].resume = a.Here();
            break;
        case Class::TableBranch:
            a.TableBranch(insn, cold[i].label);
            cold[i].resume = a.Here();
            break;
        case Class::Dual:
        case Class::Single:
        case Class::SingleExtra:
            a.Memory(insn, cold[i].label);
            cold[i].resume = a.Here();
            break;
        default:
            if (a.Other(insn)) break;
            // Consecutive unconditional reference steps need only one round trip.
            cold[i].unconditional_step = cond == 14 && !insn.it_state && !insn.it;
            if (!i || !cold[i - 1].unconditional_step || !cold[i].unconditional_step) a.B(cold[i].label);
            cold[i].resume = a.Here();
            break;
        }
        if (insn.flow == Flow::Return) {
            a.MOV(W16, insn.target);
            a.EOR(W16, W15, W16);
            a.CBNZ(W16, cold[i].guard);
        } else if (insn.flow == Flow::Indirect) {
            if (refund) a.ADD(X22, X22, refund);
            a.B(a.To(stubs.indirect));
        }
        a.l(skip);
    }
    if (trace.fall_through) a.Link(trace.resume_pc);
    a.l(budget);
    a.Leave({Exit::Budget, 0, trace.instructions[0].pc, trace.count});
    for (unsigned i = 0; i < trace.count; ++i) {
        const auto& insn = trace.instructions[i];
        if (!cold[i].resume && insn.flow != Flow::Return) continue;
        Site site{Exit::Slow, 0, cold[i].resume, trace.count - i, insn};
        if (insn.stale_flags) {
            site.recipe = recipes.front();
            recipes = recipes.subspan(1);
        }
        if (cold[i].resume) {
            a.l(cold[i].label);
            if (cold[i].unconditional_step && i + 1 < trace.count && cold[i + 1].unconditional_step)
                site.exit = Exit::SlowNext;
            a.Leave(site);
        }
        if (insn.flow == Flow::Return) {
            // A load fault and a failed prediction share one recipe but differ by one retirement.
            a.l(cold[i].guard);
            site.exit = Exit::Guard;
            --site.refund;
            a.Leave(site);
        }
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
    a.ADD(X16, X24, X16, AddSubShift::LSR, 32);
    a.BR(X16);
    a.l(miss);
    a.MOV(X30, XZR);

    stubs.leave = a.offset();
    for (int i = 0; i < 16; i += 2)
        a.STP(WReg(i), WReg(i + 1), X19, i * 4);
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
