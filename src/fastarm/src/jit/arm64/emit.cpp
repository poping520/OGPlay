#include "code.h"
#include "vfp.h"
#include "simd.h"

#include <oaknut/oaknut.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <type_traits>

namespace fastarm::jit {
namespace {
using namespace oaknut;
using namespace oaknut::util;
using arm64::Forward;

// w0-w14 = r0-r14 (always zero extended), NZCV = guest NZCV. w15 also carries indirect targets.
// x19 = Context, x20/x21 = permission bytes/direct base, x22 = remaining budget, x23 = jump table,
// x24 = execution base, x27-x28 = checked host pointers.
// x15-x17, x25-x26 are scratch. x18 is reserved, x30 identifies a cold site.
constexpr auto Flags = SystemReg::NZCV;

bool ReferenceConversion(const VfpFields& f) {
    switch (f.op) {
    case VfpOp::FromHalf:
    case VfpOp::ToHalf:
    case VfpOp::FromFixed:
    case VfpOp::ToFixed: return true;
    case VfpOp::ToInt: return !f.option;
    default: return false;
    }
}

// Jump to the translation of w15, or fall through on a miss. Same fold as JumpIndex.
// A single acquire observes a matching tag and offset together.
void EmitLookup(VectorCodeGenerator& a) {
    a.EOR(W16, W15, W15, LogShift::LSR, FA_JUMP_CACHE_FOLD);
    a.UBFX(W16, W16, 1, kJumpBits);
    a.ADD(X16, X23, X16, AddSubShift::LSL, 3);
    a.LDAR(X16, X16);
    a.EOR(W17, W16, W15);
    a.CBNZ(W17, std::ptrdiff_t{12});
    a.ADD(X16, X24, X16, AddSubShift::LSR, 32);
    a.BR(X16);
}

// A switch, as opposed to a call, return or import stub.
bool IsJumpTable(const Instruction& insn) {
    const DataFields f(insn.word);
    return insn.cls == Class::TableBranch || (insn.cls == Class::Single && Bit(insn.word, 25)) ||
           (insn.cls == Class::DataProcessing && f.UsesRn() && f.rn == 15);
}

// Only immediate transfers have a reusable displacement. Scale is the ARM64
// offset unit (a double VFP register still only requires guest word alignment).
struct Transfer {
    int offset;
    int size;
    int scale;
    bool load;
};

Transfer Describe(const Instruction& insn) {
    const auto w = insn.word;
    const bool up = Bit(w, 23), pre = Bit(w, 24), load = Bit(w, 20);
    const int imm = static_cast<int>(insn.imm);
    const int offset = up ? imm : -imm;
    switch (insn.cls) {
    case Class::Single:
    case Class::SingleExtra:
    case Class::Dual: {
        const bool extra = insn.cls != Class::Single;
        const bool dual = insn.cls == Class::Dual;
        if (extra ? !Bit(w, 22) : Bit(w, 25)) return {};
        const int size = dual ? 8 : extra ? (Bits(w, 6, 5) == 2 ? 1 : 2) : (Bit(w, 22) ? 1 : 4);
        return {pre ? offset : 0, size, dual ? 4 : size, dual ? !Bit(w, 5) : load};
    }
    case Class::Multiple: {
        const int size = 4 * std::popcount(w & 65535);
        return {up ? (pre ? 4 : 0) : (pre ? -size : 4 - size), size, 4, load};
    }
    case Class::VfpSingle: {
        const int size = Bit(w, 8) ? 8 : 4;
        return {offset, size, size, load};
    }
    case Class::VfpMultiple: return {up ? 0 : -imm, imm & (Bit(w, 8) ? ~7 : ~3), Bit(w, 8) ? 8 : 4, load};
    default: return {};
    }
}

struct Cached {
    unsigned reg = 0;
    unsigned offset = 0;
    bool first = false;
};

struct Emitter : arm64::SimdEmitter {
    Emitter(Block& block, const Trace& trace, Stubs stubs, std::uint32_t start)
        : SimdEmitter(block.code.words), block(block), trace(trace), stubs(stubs), start(start) {}

    std::uint32_t Here() const { return start + offset(); }

    std::ptrdiff_t To(std::uint32_t destination) const { return std::ptrdiff_t(destination) - Here(); }

    void Leave(Site site) {
        site.offset = Here();
        block.sites.push_back(site);
        BL(To(stubs.leave));
    }

    // An unconditional SVC ends its trace. Unlike BL, ADR leaves the host's return
    // predictor alone, so that the RET of the stub goes back to C++ as predicted.
    void LeaveForService(const Instruction& insn) {
        dw(0x1000005E);  // ADR X30, #8: just past the B, where a BL would leave it
        block.sites.push_back({Exit::Slow, Here(), 0, 1, insn});
        B(To(stubs.leave));
    }

    // The stub can branch directly to leave with this BL's LR. On failure
    // the original operands and all flags are intact. Never resume across a hook.
    void LeaveVia(std::uint32_t stub, const Instruction& insn, unsigned refund) {
        block.sites.push_back({Exit::Slow, Here(), 0, refund, insn});
        BL(To(stub));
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
        Forward done, small;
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

    // The last aligned unit of the interval carries into bit 12 exactly on
    // a crossing. Rounding its offset down preserves the low alignment bits.
    void CheckPage(WReg address, bool load, unsigned size, Forward& slow, unsigned align = 0, bool mixed = false) {
        if (!align) align = std::min(size, 4U);
        LSR(W16, address, AddressSpace::kPageBits);
        LDRB(W16, X20, X16);
        const unsigned last = (size - 1) & ~(align - 1);
        if (last) {
            AND(W17, address, AddressSpace::kPageSize - 1);
            ADD(W17, W17, last);
            AND(W17, W17, ~(AddressSpace::kPageSize - align));
            CBNZ(W17, slow);
        } else if (align == 4) {
            AND(W17, address, 3);
            CBNZ(W17, slow);
        } else if (align == 2)
            TBNZ(address, 0, slow);
        if (load || mixed) TBZ(W16, 0, slow);
        if (!load || mixed) TBZ(W16, 1, slow);
    }

    WReg Address(WReg base, int offset) {
        if (!offset) return base;
        if (offset > 0)
            ADD(W25, base, offset);
        else
            SUB(W25, base, -offset);
        return W25;
    }

    unsigned ends[2]{};
    int offsets[kMaxTraceInstructions];
    std::uint8_t pointer[kMaxTraceInstructions]{};
    int lows[2];

    bool Live(unsigned i) const { return ends[0] > i || ends[1] > i; }

    // Track only definite constant changes. MayWrite includes the base even
    // for a single or dual transfer without writeback, so handle those here.
    static bool Adjust(const Instruction& insn, unsigned rn, int& delta) {
        const auto w = insn.word;
        const auto base = Bits(w, 19, 16);
        const bool always = w >> 28 == 14 && !insn.it_state;
        if (insn.cls == Class::DataProcessing) {
            if (Bits(w, 15, 12) != rn) return true;
            const DataFields f(w);
            if (f.Compare()) return true;
            if (!always || base != rn || !f.immediate || (f.opcode != 2 && f.opcode != 4) || insn.imm > 4095)
                return false;
            delta += f.opcode == 4 ? int(insn.imm) : -int(insn.imm);
            return true;
        }
        int amount = insn.imm;
        if (insn.cls >= Class::Single && insn.cls <= Class::Dual) {
            const bool dual = insn.cls == Class::Dual;
            if ((dual ? !Bit(w, 5) : Bit(w, 20)) && (Bits(w, 15, 12) == rn || (dual && Bits(w, 11, 8) == rn)))
                return false;
            if (base != rn || (Bit(w, 24) && !Bit(w, 21))) return true;
            if (insn.cls == Class::Single ? Bit(w, 25) : !Bit(w, 22)) return false;
        } else if (insn.cls == Class::Multiple || insn.cls == Class::VfpMultiple) {
            if (insn.cls == Class::Multiple) {
                if (Bit(w, 20) && Bit(w, rn)) return false;
                amount = 4 * std::popcount(w & 65535);
            }
            if (base != rn || !Bit(w, 21)) return true;
        } else
            return !Bit(MayWrite(w, insn.cls), rn);
        if (!always) return false;
        delta += Bit(w, 23) ? amount : -amount;
        return true;
    }

    // Reserve a pointer only up to its last use. Record offsets relative to
    // the initial guest base, even if a later member writes the base back.
    Cached GroupAccess(unsigned i, Forward& retry) {
        if (pointer[i]) return {pointer[i], unsigned(offsets[i] - lows[pointer[i] - 27])};
        const auto& insn = trace.instructions[i];
        const unsigned rn = Bits(insn.word, 19, 16);
        if (!block.group_transfers || rn == 15 || insn.it_state || insn.word >> 28 != 14) return {};
        const unsigned slot = ends[0] > i;
        if (ends[slot] > i) return {};
        const auto t = Describe(insn);
        if (!t.size) return {};
        unsigned last = i;
        int low = t.offset, high = t.offset + t.size, scale = t.scale;
        bool mixed = false;
        int delta = 0;
        for (unsigned j = i + 1; j < trace.count; ++j) {
            if (!Adjust(trace.instructions[j - 1], rn, delta)) break;
            const auto& next = trace.instructions[j];
            if (Bits(next.word, 19, 16) != rn || next.it_state || next.word >> 28 != 14) continue;
            auto m = Describe(next);
            if (!m.size) continue;
            m.offset += delta;
            const int start = std::min(low, m.offset);
            const int end = std::max(high, m.offset + m.size);
            // Bound speculative crossings and keep every scaled offset encodable, including pairs.
            if (end - start > 96 || start < -4095 || ((low - start) & (scale - 1)) ||
                ((m.offset - start) & (m.scale - 1)))
                break;
            low = start;
            high = end;
            scale = std::max(scale, m.scale);
            mixed |= m.load != t.load;
            last = j;
            pointer[j] = 27 + slot;
            offsets[j] = m.offset;
        }
        if (last == i) return {};
        ends[slot] = last;
        lows[slot] = low;
        const auto address = Address(WReg(rn), low);
        CheckPage(address, t.load, high - low, retry, std::min(scale, 4), mixed);
        ADD(XReg(27 + slot), X21, address.toX());
        return {27 + slot, unsigned(t.offset - low), true};
    }

    void Pair(bool load, WReg first, WReg second, XReg ptr, unsigned offset) {
        if (load)
            LDP(first, second, ptr, offset);
        else
            STP(first, second, ptr, offset);
    }

    void Multiple(const Instruction& insn, Forward& slow, Cached cached) {
        const auto w = insn.word;
        const WReg base(Bits(w, 19, 16));
        const bool up = Bit(w, 23), load = Bit(w, 20);
        auto list = w & 0xFFFF;
        const unsigned size = 4 * std::popcount(list);
        const bool pre = Bit(w, 24);
        const XReg ptr(cached.reg ? cached.reg : 16);
        WReg address = base;
        if (!cached.reg) {
            address = Address(base, Describe(insn).offset);
            CheckPage(address, load, size, slow);
            ADD(X16, X21, address.toX());
        }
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
                Pair(load, first, take(), ptr, cached.offset + offset);
            else if (load)
                LDR(first, ptr, cached.offset + offset);
            else
                STR(first, ptr, cached.offset + offset);
        }
        if (Bit(w, 21)) {
            if (up)
                ADD(base, base, size);
            else if (pre && !cached.reg)
                MOV(base, address);
            else
                SUB(base, base, size);
        }
    }

    void TableBranch(const Instruction& insn, Forward& slow) {
        const auto w = insn.word;
        const bool half = Bit(w, 20);
        const auto rn = Bits(w, 19, 16);
        MOV(W26, insn.pc_operand);
        ADD(W25, rn == 15 ? W26 : WReg(rn), WReg(w & 15), AddSubShift::LSL, half ? 1 : 0);
        CheckPage(W25, true, half ? 2 : 1, slow);
        if (half)
            LDRH(W15, X21, X25);
        else
            LDRB(W15, X21, X25);
        ADD(W15, W26, W15, AddSubShift::LSL, 1);
        ORR(W15, W15, 1);
    }

    void Memory(const Instruction& insn, Forward& slow, Cached cached) {
        const auto w = insn.word;
        const bool dual = insn.cls == Class::Dual;
        const bool extra = insn.cls == Class::SingleExtra || dual;
        const bool pre = Bit(w, 24), up = Bit(w, 23);
        const bool load = dual ? !Bit(w, 5) : Bit(w, 20);
        const auto rn = Bits(w, 19, 16);
        const WReg base(rn == 15 ? 26 : rn);
        const WReg rt(Bits(w, 15, 12));
        const unsigned size = dual ? 8 : extra ? (Bits(w, 6, 5) == 2 ? 1 : 2) : (Bit(w, 22) ? 1 : 4);
        const bool writeback = !pre || Bit(w, 21);
        if (rn == 15) MOV(base, insn.pc_operand & ~3U);
        WReg moved = W25;
        if (cached.reg)
            moved = base;
        else if (extra ? !Bit(w, 22) : Bit(w, 25)) {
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
        if (!cached.reg) CheckPage(address, load, size, slow);
        if (dual) {
            if (!cached.reg) ADD(X16, X21, address.toX());
            Pair(load, rt, WReg(Bits(w, 11, 8)), XReg(cached.reg ? cached.reg : 16), cached.offset);
        } else {
            const auto transfer = [&](XReg ptr, auto index) {
                if (load) {
                    if (size == 4)
                        LDR(rt, ptr, index);
                    else if (size == 2) {
                        if (Bit(w, 6))
                            LDRSH(rt, ptr, index);
                        else
                            LDRH(rt, ptr, index);
                    } else if (extra)
                        LDRSB(rt, ptr, index);
                    else
                        LDRB(rt, ptr, index);
                } else if (size == 4)
                    STR(rt, ptr, index);
                else if (size == 2)
                    STRH(rt, ptr, index);
                else
                    STRB(rt, ptr, index);
            };
            if (cached.reg)
                transfer(XReg(cached.reg), cached.offset);
            else
                transfer(X21, address.toX());
        }
        if (writeback && cached.reg && insn.imm) {
            if (up)
                ADD(base, base, insn.imm);
            else
                SUB(base, base, insn.imm);
        } else if (writeback && moved.index() != base.index())
            MOV(base, moved);
    }

    enum class Mode { Unknown, Scalar, Neon };
    Mode mode = Mode::Unknown;

    // HookScope enters scalar mode with 1 or 65. Bit 1 marks the fixed SIMD mode.
    // Both bits may be set when the two control words coincide.
    void Prepare(Mode needed) {
        if (mode == needed) return;
        Forward ready;
        LDR(X16, X19, FA_CTX_VFP_ACTIVE);
        TBNZ(X16, needed == Mode::Scalar ? 0 : 1, ready);
        BL(To(needed == Mode::Scalar ? stubs.vfp : stubs.neon));
        l(ready);
        mode = needed;
    }

    // A single binary operation between scalar runs can often keep scalar FPCR.
    // Do not pay for operand tests in a stream of vector arithmetic.
    void PrepareNeon(const NeonFields& f, unsigned i) {
        if (!NeedsNeonMode(f.op) || mode == Mode::Neon) return;
        using enum NeonOp;
        if (mode == Mode::Scalar && f.op <= FPMin && f.op != FMla && f.op != FMls && !f.scalar) {
            for (++i; i < trace.count; ++i) {
                const auto& next = trace.instructions[i];
                if (next.cls == Class::NeonData && NeedsNeonMode(DecodeNeon(next.word).op)) break;
                if (next.cls != Class::VfpData && next.cls != Class::VfpCompare) continue;
                const auto operands = [&]<typename V>() {
                    MOV(VReg_16B(29), VReg_16B(Bind<V>(2 * f.n, true).index()));
                    MOV(VReg_16B(30), VReg_16B(Bind<V>(2 * f.m, true).index()));
                };
                if (f.count == 4)
                    operands.template operator()<QReg>();
                else
                    operands.template operator()<DReg>();
                BL(To(stubs.check_neon));
                mode = Mode::Unknown;
                return;
            }
        }
        Prepare(Mode::Neon);
    }

    void PrepareVfp(const VfpFields& f) {
        if (ReferenceConversion(f)) return;
        switch (f.op) {
        case VfpOp::Move:
        case VfpOp::Immediate:
        case VfpOp::Abs:
        case VfpOp::Neg: return;
        default: break;
        }
        // Dominate both successors of a predicated operation.
        Prepare(Mode::Scalar);
    }

    template <typename V>
    void Compare(const VfpFields& f, bool preserve) {
        const V d = Bind<V>(f.d, true);
        if (preserve) MRS(X17, Flags);
        if (f.op == VfpOp::CompareZero) {
            if (f.option)
                FCMPE(d, 0.0);
            else
                FCMP(d, 0.0);
        } else {
            const V m = Bind<V>(f.m, true);
            if (f.option)
                FCMPE(d, m);
            else
                FCMP(d, m);
        }
        MRS(X16, Flags);
        STR(W16, X19, FA_CTX_FPSCR_NZCV);
        if (preserve) MSR(Flags, X17);
    }

    template <typename V>
    bool VfpData(const VfpFields& f, std::uint32_t w) {
        if (ReferenceConversion(f)) return false;
        const auto offset = FA_CTX_VFP + 4 * f.d;
        switch (f.op) {
        case VfpOp::ToInt: {
            const V m = Bind<V>(f.m, true);
            const auto d = Bind<SReg>(f.d, false);
            if constexpr (std::is_same_v<V, DReg>) {
                if (f.is_signed)
                    FCVTZS(W16, m);
                else
                    FCVTZU(W16, m);
                FMOV(d, W16);
            } else {
                if (f.is_signed)
                    FCVTZS(d, m);
                else
                    FCVTZU(d, m);
            }
            STR(d, X19, offset);
            return true;
        }
        case VfpOp::FromInt: {
            const auto m = Bind<SReg>(f.m, true);
            const V d = Bind<V>(f.d, false);
            if constexpr (std::is_same_v<V, DReg>) {
                FMOV(W16, m);
                if (f.is_signed)
                    SCVTF(d, W16);
                else
                    UCVTF(d, W16);
            } else {
                if (f.is_signed)
                    SCVTF(d, m);
                else
                    UCVTF(d, m);
            }
            STR(d, X19, offset);
            return true;
        }
        case VfpOp::ToDouble:
        case VfpOp::ToSingle: {
            using OtherPrecision = std::conditional_t<std::is_same_v<V, DReg>, SReg, DReg>;
            const V m = Bind<V>(f.m, true);
            const auto d = Bind<OtherPrecision>(f.d, false);
            FCVT(d, m);
            STR(d, X19, offset);
            return true;
        }
        case VfpOp::Immediate: {
            const V d = Bind<V>(f.d, false);
            FMOV(d, FImm8(Bits(w, 19, 16) << 4 | (w & 15)));
            STR(d, X19, offset);
            return true;
        }
        default: break;
        }

        const V m = Bind<V>(f.m, true);
        const V n = f.op <= VfpOp::Div ? Bind<V>(f.n, true) : m;
        const V d = Bind<V>(f.d, f.op <= VfpOp::Nmls);
        switch (f.op) {
        case VfpOp::Mla:
        case VfpOp::Mls:
        case VfpOp::Nmla:
        case VfpOp::Nmls: {
            // FNMUL flips the sign *after* rounding, including NaNs. FSUB would
            // propagate an unnegated NaN. The accumulator is always the first addend.
            const V product(31);
            if (f.op == VfpOp::Mls || f.op == VfpOp::Nmla)
                FNMUL(product, n, m);
            else
                FMUL(product, n, m);
            if (f.op == VfpOp::Nmla || f.op == VfpOp::Nmls) FNEG(d, d);
            FADD(d, d, product);
            break;
        }
        case VfpOp::Add: FADD(d, n, m); break;
        case VfpOp::Sub: FSUB(d, n, m); break;
        case VfpOp::Mul: FMUL(d, n, m); break;
        case VfpOp::Nmul: FNMUL(d, n, m); break;
        case VfpOp::Div: FDIV(d, n, m); break;
        case VfpOp::Move: FMOV(d, m); break;
        case VfpOp::Abs: FABS(d, m); break;
        case VfpOp::Neg: FNEG(d, m); break;
        case VfpOp::Sqrt: FSQRT(d, m); break;
        default: return false;
        }
        STR(d, X19, offset);
        return true;
    }

    void MoveVfp(const Instruction& insn) {
        const auto w = insn.word;
        const WReg rt(Bits(w, 15, 12)), rn(Bits(w, 19, 16));
        const bool load = Bit(w, 20);
        const bool pair = insn.cls == Class::VfpMovePair;
        const bool wide = pair && Bit(w, 8);
        const unsigned word = pair ? VfpWord(w & 15, Bit(w, 5), wide) : VfpMoveWord(w);
        if (wide) {
            const auto d = Bind<DReg>(word, load);
            if (load) {
                FMOV(X16, d);
                MOV(rt, W16);
                LSR(rn.toX(), X16, 32);
            } else {
                ORR(X16, rt.toX(), rn.toX(), LogShift::LSL, 32);
                FMOV(d, X16);
                STR(d, X19, FA_CTX_VFP + 4 * word);
            }
            return;
        }
        for (unsigned i = 0; i <= unsigned(pair); ++i) {
            const auto s = Bind<SReg>(word + i, load);
            if (load)
                FMOV(i ? rn : rt, s);
            else {
                FMOV(s, i ? rn : rt);
                STR(s, X19, FA_CTX_VFP + 4 * (word + i));
            }
        }
    }

    template <typename V>
    void VfpSingle(const Instruction& insn, Forward& slow, Cached cached) {
        const auto w = insn.word;
        const auto rn = Bits(w, 19, 16);
        const auto t = Describe(insn);
        const auto first = VfpWord(Bits(w, 15, 12), Bit(w, 22), std::is_same_v<V, DReg>);
        const auto reg = Bind<V>(first, !t.load);
        if (!cached.reg) {
            WReg address = W25;
            if (rn == 15)
                MOV(address, insn.pc_operand + t.offset);
            else
                address = Address(WReg(rn), t.offset);
            CheckPage(address, t.load, t.size, slow);
            if (t.load)
                LDR(reg, X21, address.toX());
            else
                STR(reg, X21, address.toX());
        } else if (t.load)
            LDR(reg, XReg(cached.reg), cached.offset);
        else
            STR(reg, XReg(cached.reg), cached.offset);
        if (t.load) STR(reg, X19, FA_CTX_VFP + 4 * first);
    }

    template <typename V>
    void VfpMultiple(const Instruction& insn, Forward& slow, Cached cached) {
        constexpr bool wide = std::is_same_v<V, DReg>;
        constexpr unsigned step = wide ? 2 : 1;
        const auto w = insn.word;
        const auto rn = Bits(w, 19, 16);
        const bool load = Bit(w, 20), up = Bit(w, 23);
        const unsigned first = VfpWord(Bits(w, 15, 12), Bit(w, 22), wide);
        // An odd double list still includes the extra word in the base adjustment.
        const unsigned count = (w & 255) & ~(step - 1);
        const WReg base(rn == 15 ? 26 : rn);
        if (rn == 15) MOV(base, insn.pc_operand);
        const XReg ptr(cached.reg ? cached.reg : 16);
        WReg address = base;
        if (!cached.reg) {
            address = Address(base, up ? 0 : -int(insn.imm));
            CheckPage(address, load, count * 4, slow);
            ADD(X16, X21, address.toX());
        }
        for (unsigned i = 0; i < count; i += 2 * step) {
            const auto r = Bind<V>(first + i, !load);
            if (i + step < count) {
                const auto s = Bind<V>(first + i + step, !load);
                if (load) {
                    LDP(r, s, ptr, cached.offset + i * 4);
                    STR(r, X19, FA_CTX_VFP + 4 * (first + i));
                    STR(s, X19, FA_CTX_VFP + 4 * (first + i + step));
                } else
                    STP(r, s, ptr, cached.offset + i * 4);
            } else if (load) {
                LDR(r, ptr, cached.offset + i * 4);
                STR(r, X19, FA_CTX_VFP + 4 * (first + i));
            } else
                STR(r, ptr, cached.offset + i * 4);
        }
        if (Bit(w, 21)) {
            if (up)
                ADD(base, base, insn.imm);
            else if (!cached.reg)
                MOV(base, address);
            else
                SUB(base, base, insn.imm);
        }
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
        Forward done;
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
                Forward done;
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
            case 1: STR(WZR, X19, FA_CTX_SIZE); break;  // CLREX
            default: return false;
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

void Analyze(Trace& trace, std::vector<FlagRecipe>& recipes) {
    // Other reference exits (Slow, Helper, Exclusive through NeonMemory and VfpControl)
    // already demand all flags in EffectsOf. Transfers and return guards have recipes.
    // A conversion can also lose its continuation, even though it never calls the host.
    std::array<unsigned, kMaxTraceInstructions> conversions;
    unsigned count = 0;
    for (unsigned i = 0; i < trace.count; ++i) {
        auto& insn = trace.instructions[i];
        if (insn.cls == Class::VfpData && ReferenceConversion(DecodeVfpData(insn.word))) {
            conversions[count++] = i;
            insn.cls = Class::Slow;
        }
    }
    FindDeadLinks(trace);
    recipes.clear();
    AnalyzeFlags(trace, &recipes,
                 [](void* p) -> FlagRecipe& { return static_cast<std::vector<FlagRecipe>*>(p)->emplace_back(); });
    // Only the analyses see a barrier. Both the emitter and ReferenceStep need the real class.
    for (unsigned i = 0; i < count; ++i)
        trace.instructions[conversions[i]].cls = Class::VfpData;
}

void Emit(Block& block, const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start) {
    block.code.words.clear();
    block.sites.clear();
    Emitter a(block, trace, stubs, start);
    Forward budget;

    struct Cold {
        Forward label;
        Forward guard;
        bool retry = false;
        bool unconditional_step = false;
        bool redispatch = false;
        bool slow_next = false;
        std::uint32_t resume = 0;
    };

    std::array<Cold, kMaxTraceInstructions> cold;
    std::uint64_t pending = 0;
    bool service = false;
    static_assert(kMaxTraceInstructions <= 64);
    a.SUB(X22, X22, trace.count);
    a.TBNZ(X22, 63, budget);
    for (unsigned i = 0; i < trace.count; ++i) {
        const auto& insn = trace.instructions[i];
        if (insn.flow == Flow::KnownReturn || insn.cls == Class::Nop) continue;
        const auto w = insn.word;
        const auto cond = w >> 28;
        const auto refund = trace.count - i - 1;
        service = !refund && w >> 24 == 0xEF && !insn.it_state;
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
        NeonFields simd;
        if (insn.cls == Class::NeonData) {
            simd = DecodeNeon(w);
            a.PrepareNeon(simd, i);
        }
        VfpFields fp;
        if (insn.cls == Class::VfpData || insn.cls == Class::VfpCompare) {
            fp = DecodeVfpData(w);
            a.PrepareVfp(fp);
        }
        Forward skip;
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
        case Class::TableBranch:
            a.TableBranch(insn, cold[i].label);
            cold[i].resume = a.Here();
            break;
        case Class::Multiple:
        case Class::Dual:
        case Class::Single:
        case Class::SingleExtra:
        case Class::VfpSingle:
        case Class::VfpMultiple: {
            auto& exit = cold[i];
            const auto cached = a.GroupAccess(i, exit.label);
            if (insn.cls == Class::Multiple)
                a.Multiple(insn, exit.label, cached);
            else if (insn.cls == Class::VfpSingle) {
                if (Bit(w, 8))
                    a.VfpSingle<DReg>(insn, exit.label, cached);
                else
                    a.VfpSingle<SReg>(insn, exit.label, cached);
            } else if (insn.cls == Class::VfpMultiple) {
                if (Bit(w, 8))
                    a.VfpMultiple<DReg>(insn, exit.label, cached);
                else
                    a.VfpMultiple<SReg>(insn, exit.label, cached);
            } else
                a.Memory(insn, exit.label, cached);
            if (!cached.reg || cached.first) {
                exit.retry = cached.first;
                exit.resume = a.Here();
            }
            break;
        }
        case Class::VfpControl: {
            const WReg rt(Bits(w, 15, 12));
            if (Bit(w, 20)) {
                a.BL(a.To(stubs.vmrs));
                a.MOV(rt, W15);
            } else {
                a.MOV(W15, rt);
                a.LeaveVia(stubs.vmsr, insn, refund + 1);
            }
            break;
        }
        case Class::VfpMove:
        case Class::VfpMovePair: a.MoveVfp(insn); break;
        case Class::VfpCompare: {
            const bool forward = cond == 14 && i + 1 < trace.count &&
                                 trace.instructions[i + 1].cls == Class::VfpFlags &&
                                 trace.instructions[i + 1].word >> 28 == 14;
            if (fp.wide)
                a.Compare<DReg>(fp, insn.live_flags != 0);
            else
                a.Compare<SReg>(fp, insn.live_flags != 0);
            if (forward) ++i;
            break;
        }
        case Class::VfpFlags:
            a.LDR(W16, X19, FA_CTX_FPSCR_NZCV);
            a.MSR(Flags, X16);
            break;
        case Class::VfpData:
            if (fp.wide ? a.VfpData<DReg>(fp, w) : a.VfpData<SReg>(fp, w)) break;
            [[fallthrough]];
        default:
            if (insn.cls == Class::NeonData && a.Neon(simd, w)) break;
            if (insn.cls == Class::NeonMemory && a.NeonMemory(w, cold[i].label)) {
                cold[i].resume = a.Here();
                cold[i].redispatch = true;
                break;
            }
            if ((insn.cls == Class::NeonDuplicate || insn.cls == Class::Slow) && a.NeonCore(w)) break;
            if (insn.cls == Class::Exclusive && !Bits(w, 22, 21)) {
                const bool load = Bit(w, 20);
                const WReg base(Bits(w, 19, 16));
                if (insn.imm)
                    a.ADD(W15, base, insn.imm);
                else
                    a.MOV(W15, base);
                if (!load) a.MOV(W25, WReg(w & 15));
                a.LeaveVia(load ? stubs.ldrex : stubs.strex, insn, refund + 1);
                a.MOV(WReg(Bits(w, 15, 12)), W15);
                break;
            }
            if (a.Other(insn)) break;
            if (service) {
                a.LeaveForService(insn);
                break;
            }
            a.mode = Emitter::Mode::Unknown;
            a.ForgetVfp();
            // Consecutive unconditional reference steps need only one round trip.
            cold[i].unconditional_step = cond == 14 && !insn.it_state && !insn.it;
            if (i && cold[i - 1].unconditional_step && cold[i].unconditional_step)
                cold[i - 1].slow_next = true;
            else
                a.B(cold[i].label);
            cold[i].resume = a.Here();
            break;
        }
        // A C++ exit cannot resume with live host pointers, V registers or an assumed NEON mode.
        if (cold[i].resume || insn.flow == Flow::Return) {
            pending |= std::uint64_t{1} << i;
            if (a.Live(i) || a.vfp_age || a.mode == Emitter::Mode::Neon) cold[i].redispatch = true;
        }
        if (cond < 14 && (insn.cls >= Class::NeonData || insn.cls == Class::Slow)) a.ForgetVfp();
        if (insn.flow == Flow::Return) {
            a.MOV(W16, insn.target);
            a.EOR(W16, W15, W16);
            a.CBNZ(W16, cold[i].guard);
        } else if (insn.flow == Flow::Indirect) {
            if (refund) a.ADD(X22, X22, refund);
            // The host predicts calls better by their own BR, but data-dependent switches by a common one.
            if (IsJumpTable(insn)) {
                a.B(a.To(stubs.indirect));
            } else {
                EmitLookup(a);
                a.B(a.To(stubs.indirect_miss));
            }
        }
        a.l(skip);
    }
    if (trace.fall_through && !service) a.Link(trace.resume_pc);
    a.l(budget);
    a.Leave({Exit::Budget, 0, trace.instructions[0].pc, trace.count});
    for (; pending; pending &= pending - 1) {
        const unsigned i = std::countr_zero(pending);
        const auto& insn = trace.instructions[i];
        Site site{Exit::Slow, 0, cold[i].resume, trace.count - i, insn};
        if (insn.stale_flags) {
            // A cached transfer has no slow site but may still have a flag recipe.
            while (recipes.front().ordinal < i)
                recipes = recipes.subspan(1);
            site.recipe = recipes.front();
        }
        if (cold[i].resume) {
            a.l(cold[i].label);
            if (cold[i].slow_next) site.exit = Exit::SlowNext;
            if (cold[i].redispatch) site.resume = 0;
            if (cold[i].retry) {
                site.exit = Exit::Retry;
                site.resume = trace.instructions[0].pc;
            }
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
    // TBZ targets are instructions within this buffer, at most 32 KiB - 4 bytes ahead.
    if (block.code.Bytes().size() > kMaxTraceBytes) throw std::length_error("arm64 trace exceeds TBZ range");
}

std::uint32_t PatchValue(std::uint32_t site, std::uint32_t target) {
    const auto distance = static_cast<std::int32_t>(target) - static_cast<std::int32_t>(site);
    std::uint32_t word;
    CodeGenerator(&word).B(distance);
    return word;
}

namespace {
void EmitEnvironment(VectorCodeGenerator& a, Stubs& stubs) {
    // X16 is the previous active mask. Save the embedder's state only on first use.
    Label enter, active, control_ready, different;
    stubs.vfp = a.offset();
    a.MOV(W25, 1);
    a.B(enter);
    stubs.neon = a.offset();
    a.MOV(W25, 2);
    a.l(enter);
    a.MRS(X17, SystemReg::FPCR);
    a.LDR(W26, X19, FA_CTX_FPSCR);
    a.CBNZ(X16, active);
    a.STR(X17, X19, FA_CTX_HOST_FPCR);
    a.MRS(X16, SystemReg::FPSR);
    a.STR(X16, X19, FA_CTX_HOST_FPSR);
    a.BIC(X16, X16, X26);
    a.CBZ(X16, active);
    a.MSR(SystemReg::FPSR, XZR);
    a.l(active);
    constexpr unsigned fixed = 0x03000000;
    a.AND(W26, W26, kFpscrControl);
    // StandardFPSCRValue retains AHP, even though these operations use only F32.
    constexpr unsigned ahp = 1U << 26;
    a.EOR(W16, W26, fixed);
    a.AND(W16, W16, kFpscrControl & ~ahp);
    a.CBNZ(W16, different);
    a.MOV(W25, 3);
    a.l(different);
    Label scalar;
    a.TBZ(W25, 1, scalar);
    a.AND(W26, W26, ahp);
    a.ORR(W26, W26, fixed);
    a.l(scalar);
    a.EOR(X17, X17, X26);
    a.CBZ(X17, control_ready);
    a.MSR(SystemReg::FPCR, X26);
    a.l(control_ready);
    a.STR(X25, X19, FA_CTX_VFP_ACTIVE);
    a.RET();

    // Both inputs must be zero or have magnitude in [2^-51, 2^126).
    // Doubling the raw bits drops the sign. Subtracting the lower bound
    // maps zero to 0xb4000000 and all smaller nonzero magnitudes above it.
    // Neither a product nor cancellation can then be tiny. No NaN, infinity
    // or subnormal can enter, and rounding must already be nearest-even.
    stubs.check_neon = a.offset();
    Label switch_mode, keep;
    a.LDR(W16, X19, FA_CTX_FPSCR);
    a.AND(W16, W16, 3U << 22);
    a.CBNZ(W16, switch_mode);
    const VReg_4S high(28), x(29), y(30), limit(31);
    a.ADD(x, x, x);
    a.ADD(y, y, y);
    a.UMAX(high, x, y);
    a.MOVI(limit, 76, LslSymbol::LSL, 24);
    a.SUB(x, x, limit);
    a.SUB(y, y, limit);
    a.UMAX(x, x, y);
    a.MOVI(limit, 180, LslSymbol::LSL, 24);
    a.CMHI(x, x, limit);
    a.MOVI(limit, 253, LslSymbol::LSL, 24);
    a.CMHS(high, high, limit);
    a.ORR(VReg_16B(29), VReg_16B(29), VReg_16B(28));
    a.UMAXV(S29, x);
    a.FMOV(W16, S29);
    a.CBZ(W16, keep);
    a.l(switch_mode);
    a.LDR(X16, X19, FA_CTX_VFP_ACTIVE);
    a.TBZ(X16, 1, std::ptrdiff_t(stubs.neon) - a.offset());
    a.l(keep);
    a.RET();

    stubs.vmrs = a.offset();
    Label complete;
    a.LDR(W15, X19, FA_CTX_FPSCR);
    a.LDR(W16, X19, FA_CTX_FPSCR_NZCV);
    a.LDR(X17, X19, FA_CTX_VFP_ACTIVE);
    a.ORR(W15, W15, W16);
    a.CBZ(X17, complete);
    a.MRS(X16, SystemReg::FPSR);
    // Guest FPSR contains only cumulative exception bits (including QC).
    a.MOV(W17, kFpscrFlags);
    a.AND(W16, W16, W17);
    a.ORR(W15, W15, W16);
    a.l(complete);
    a.RET();

    stubs.vmsr = a.offset();
    Label done;
    constexpr unsigned modes = kFpscrControl | kFpscrLength | (3U << 20);
    a.LDR(W16, X19, FA_CTX_FPSCR);
    a.MOV(W17, modes);
    a.EOR(W16, W16, W15);
    a.AND(W16, W16, W17);
    a.CBNZ(W16, std::ptrdiff_t(stubs.leave) - a.offset());
    a.MOV(W17, modes | kFpscrFlags);
    a.AND(W16, W15, W17);
    a.STR(W16, X19, FA_CTX_FPSCR);
    a.AND(W16, W15, 0xF0000000);
    a.STR(W16, X19, FA_CTX_FPSCR_NZCV);
    a.LDR(X16, X19, FA_CTX_VFP_ACTIVE);
    a.CBZ(X16, done);
    a.MSR(SystemReg::FPSR, XZR);
    a.l(done);
    a.RET();
}

// W15 = address in, value/status out. W25 = desired word. Fail to the caller's
// slow site before consuming a reservation or writing a guest register.
void EmitExclusive(VectorCodeGenerator& a, Stubs& stubs) {
    const auto leave = [&] { return std::ptrdiff_t(stubs.leave) - a.offset(); };
    const auto alignment = [&] {
        a.AND(W16, W15, 3);
        a.CBNZ(W16, leave());
    };
    const auto slot = [&] {
        a.LDR(X26, X19, FA_CTX_MONITOR);
        a.UBFX(W16, W15, 3, FA_MONITOR_BITS);
        a.ADD(X26, X26, X16, AddSubShift::LSL, 3);
    };
    stubs.ldrex = a.offset();
    alignment();
    a.LSR(W16, W15, AddressSpace::kPageBits);
    a.LDRB(W17, X20, X16);
    a.TBZ(W17, 0, leave());
    slot();
    a.LDAR(X16, X26);
    a.LDR(W17, X21, X15);
    a.STR(X16, X19, FA_CTX_VERSION);
    a.STR(X17, X19, FA_CTX_EXPECTED);
    a.STR(W15, X19, FA_CTX_ADDRESS);
    a.MOV(W15, W17);
    a.MOV(W17, 4);
    a.BIC(W16, W17, W16, LogShift::LSL, 2);  // odd version invalidates the reservation
    a.STR(W16, X19, FA_CTX_SIZE);
    a.RET();

    stubs.strex = a.offset();
    Label failed, finish;
    alignment();
    a.LDR(X16, X19, FA_CTX_ADDRESS);
    a.MOVK(X15, {4, MovImm16Shift::SHL_32});
    a.EOR(X16, X16, X15);
    a.CBNZ(X16, failed);
    a.LSR(W16, W15, AddressSpace::kPageBits);
    a.LDRB(W17, X20, X16);
    a.EOR(W17, W17, 3);
    a.CBNZ(W17, leave());
    a.ADD(X17, X21, W15, AddSubExt::UXTW);
    slot();
    a.FMOV(S31, W25);
    a.LDR(X25, X19, FA_CTX_VERSION);
    a.ADD(X16, X25, 1);
#if defined(__ARM_FEATURE_ATOMICS)
    a.MOV(X15, X25);
    a.CASAL(X15, X16, X26);
    a.EOR(X15, X15, X25);
    a.CBNZ(X15, failed);
    a.LDR(W16, X19, FA_CTX_EXPECTED);
    a.FMOV(W15, S31);
    a.CASAL(W16, W15, X17);
    a.LDR(W15, X19, FA_CTX_EXPECTED);
    a.EOR(W15, W15, W16);
#else
    // Lost host exclusivity alone must not fail a strong compare-exchange.
    Label claim, stale, exchange, changed, publish;
    a.l(claim);
    a.LDAXR(X15, X26);
    a.EOR(X15, X15, X25);
    a.CBNZ(X15, stale);
    a.STLXR(W15, X16, X26);
    a.CBNZ(W15, claim);
    a.l(exchange);
    a.LDR(W16, X19, FA_CTX_EXPECTED);
    a.LDAXR(W15, X17);
    a.EOR(W15, W15, W16);
    a.CBNZ(W15, changed);
    a.FMOV(W16, S31);
    a.STLXR(W15, W16, X17);
    a.CBNZ(W15, exchange);
    a.B(publish);
    a.l(stale);
    a.CLREX();
    a.B(failed);
    a.l(changed);
    a.CLREX();
    a.l(publish);
#endif
    // Publish even on a value mismatch once this CPU has claimed the slot.
    a.ADD(X25, X25, 2);
    a.STLR(X25, X26);
    a.CBZ(W15, finish);
    a.l(failed);
    a.MOV(W15, 1);
    a.l(finish);
    a.STR(WZR, X19, FA_CTX_SIZE);
    a.RET();
}
}  // namespace

Stubs EmitStubs(CodeBuffer& code) {
    VectorCodeGenerator a(code.words);
    Stubs stubs{};
    a.STP(X29, X30, SP, PRE_INDEXED, -96);
    a.MOV(X29, SP);
    for (int i = 0; i < 10; i += 2)
        a.STP(XReg(19 + i), XReg(20 + i), SP, 16 + 8 * i);
    a.MOV(X19, X0);
    a.MOV(X17, X1);
    a.MOV(X24, X2);
    a.MOV(X23, X3);
    a.LDR(X20, X19, FA_CTX_PERMISSIONS);
    a.LDR(X21, X19, FA_CTX_DIRECT_BASE);
    a.LDR(X21, X21);
    a.LDR(X22, X19, FA_CTX_BUDGET);
    a.LDR(W16, X19, FA_CTX_NZCV);
    a.MSR(Flags, X16);
    for (int i = 0; i < 14; i += 2)
        a.LDP(WReg(i), WReg(i + 1), X19, i * 4);
    a.LDR(W14, X19, 56);
    a.BR(X17);

    stubs.indirect = a.offset();
    EmitLookup(a);
    stubs.indirect_miss = a.offset();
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
    for (int i = 0; i < 10; i += 2)
        a.LDP(XReg(19 + i), XReg(20 + i), SP, 16 + 8 * i);
    a.LDP(X29, X30, SP, POST_INDEXED, 96);
    a.RET();
    EmitEnvironment(a, stubs);
    EmitExclusive(a, stubs);
    return stubs;
}

}  // namespace fastarm::jit
