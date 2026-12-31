#pragma once

#include "code.h"
#include "neon.h"

#include <oaknut/oaknut.hpp>

#include <algorithm>
#include <array>
#include <type_traits>
#include <utility>

namespace fastarm::jit::arm64 {
using namespace oaknut;
using namespace oaknut::util;

// Target of forward branches within a trace. Nearly every memory access has one,
// and oaknut::Label would allocate its list of references.
struct Forward {
    struct Branch {
        std::uint32_t offset;
        std::uint32_t shift;  // of the displacement in the instruction word
    };

    std::array<Branch, 4> branches;
    unsigned count = 0;
};

struct SimdEmitter : VectorCodeGenerator {
    using VectorCodeGenerator::B;
    using VectorCodeGenerator::CBNZ;
    using VectorCodeGenerator::CBZ;
    using VectorCodeGenerator::l;
    using VectorCodeGenerator::TBNZ;
    using VectorCodeGenerator::TBZ;
    using VectorCodeGenerator::VectorCodeGenerator;

    void B(Forward& to) { B(Refer(to, 0)); }

    void B(Cond cond, Forward& to) { B(cond, Refer(to, 5)); }

    void CBZ(auto reg, Forward& to) { CBZ(reg, Refer(to, 5)); }

    void CBNZ(auto reg, Forward& to) { CBNZ(reg, Refer(to, 5)); }

    void TBZ(RReg reg, unsigned bit, Forward& to) { TBZ(reg, bit, Refer(to, 5)); }

    void TBNZ(RReg reg, unsigned bit, Forward& to) { TBNZ(reg, bit, Refer(to, 5)); }

    void l(const Forward& to) {
        static_assert(kMaxTraceBytes <= 32U << 10);  // reach of TBZ
        for (unsigned i = 0; i < to.count; ++i) {
            const auto [at, shift] = to.branches[i];
            set_at_offset(at, static_cast<std::uint32_t>(offset() - at) / 4 << shift, ~0U);
        }
    }

    // Records the branch emitted next, which starts out with a zero displacement.
    std::ptrdiff_t Refer(Forward& to, std::uint32_t shift) {
        to.branches.at(to.count++) = {static_cast<std::uint32_t>(offset()), shift};
        return 0;
    }

    // A trace owns V0-V7 and V16-V27. V28-V31 are scratch for operand
    // checks. V31 also holds separately rounded products and shuffle results.
    // The youngest slots include all operands of the current instruction, so replacing
    // the oldest cannot destroy a source before the instruction has read it.
    struct Slot {
        std::uint64_t words = 0;
        unsigned age = 0;
    };

    std::array<Slot, 20> slots{};
    unsigned vfp_age = 0;

    template <typename V>
    V Bind(unsigned word, bool read) {
        const auto mask = std::uint64_t{std::is_same_v<V, QReg> ? 15U : std::is_same_v<V, DReg> ? 3U : 1U} << word;
        unsigned selected = 0;
        for (unsigned i = 0; i < slots.size(); ++i) {
            auto& slot = slots[i];
            if (slot.words == mask) {
                slot.age = ++vfp_age;
                return V(i < 8 ? i : i + 8);
            }
            // Keep only one view of any word, including on a read miss.
            if (slot.words & mask) slot = {};
            if (slot.age < slots[selected].age) selected = i;
        }
        slots[selected] = {mask, ++vfp_age};
        const V reg(selected < 8 ? selected : selected + 8);
        if (read) LDR(reg, X19, FA_CTX_VFP + 4 * word);
        return reg;
    }

    void ForgetVfp() {
        if (vfp_age) {
            slots = {};
            vfp_age = 0;
        }
    }

    template <typename V>
    using Bytes = std::conditional_t<std::is_same_v<V, QReg>, VReg_16B, VReg_8B>;
    template <typename V>
    using Halves = std::conditional_t<std::is_same_v<V, QReg>, VReg_8H, VReg_4H>;
    template <typename V>
    using Words = std::conditional_t<std::is_same_v<V, QReg>, VReg_4S, VReg_2S>;
    template <typename V>
    using Longs = std::conditional_t<std::is_same_v<V, QReg>, VReg_2D, DReg>;

    static unsigned Offset(unsigned d) { return FA_CTX_VFP + 8 * d; }

    template <typename V>
    void Duplicate(unsigned d, unsigned bytes, WReg rt) {
        const auto dest = Bind<V>(2 * d, false);
        if (bytes == 1)
            DUP(Bytes<V>(dest.index()), rt);
        else if (bytes == 2)
            DUP(Halves<V>(dest.index()), rt);
        else
            DUP(Words<V>(dest.index()), rt);
        STR(dest, X19, Offset(d));
    }

    bool NeonCore(std::uint32_t w) {
        const unsigned d = Bits(w, 19, 16) + 16 * Bit(w, 7);
        const WReg rt(Bits(w, 15, 12));
        if ((w >> 28) == 15 || (w & 0x0F000F1F) != 0x0E000B10 || rt.index() == 15) return false;
        const bool load = Bit(w, 20), u = Bit(w, 23), b = Bit(w, 22), h = Bit(w, 5);
        const unsigned bytes = b ? 1 : h ? 2 : 4;
        if (!load && u) {
            const bool q = Bit(w, 21);
            if (Bit(w, 6) || (b && h) || (q && (d & 1))) return false;
            if (q)
                Duplicate<QReg>(d, bytes, rt);
            else
                Duplicate<DReg>(d, bytes, rt);
        } else {
            if (bytes == 4) return false;  // valid word lanes already use MoveVfp
            const auto dest = Bind<DReg>(2 * d, true);
            const unsigned lane = (4 * Bit(w, 21) + 2 * Bit(w, 6) + (b && h)) / bytes;
            const auto move = [&](auto element) {
                if (!load) {
                    INS(element, rt);
                    STR(dest, X19, Offset(d));
                } else if (u)
                    UMOV(rt, element);
                else
                    SMOV(rt, element);
            };
            if (b)
                move(BElem(dest.index(), lane));
            else
                move(HElem(dest.index(), lane));
        }
        return true;
    }

    // A64 structure lists need consecutive host registers. Bind V0..V3 as a
    // group, loading any displaced store operands from their write-through copy.
    template <typename V, typename Shape, typename Element>
    void Structures(const NeonTransfer& t, bool load, unsigned first) {
        const auto count = t.structures;
        constexpr bool q = std::is_same_v<V, QReg>;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned d = first + i * t.stride;
            const auto mask = std::uint64_t{q ? 15U : 3U} << (2 * d);
            const bool hit = slots[i].words == mask;
            for (auto& slot : slots)
                if (slot.words & mask) slot = {};
            slots[i] = {mask, ++vfp_age};
            if (!hit && (!load || (t.single && !t.replicate))) LDR(V(i), X19, Offset(d));
        }
        const auto transfer = [&]<int... I>(std::integer_sequence<int, I...>) {
            const auto regs = List(Shape(I)...);
            if (t.replicate) {
                if constexpr (sizeof...(I) == 1) LD1R(regs, X16);
                if constexpr (sizeof...(I) == 2) LD2R(regs, X16);
                if constexpr (sizeof...(I) == 3) LD3R(regs, X16);
                if constexpr (sizeof...(I) == 4) LD4R(regs, X16);
                return;
            }
            const auto access = [&](auto list) {
                if constexpr (sizeof...(I) == 1) load ? LD1(list, X16) : ST1(list, X16);
                if constexpr (sizeof...(I) == 2) load ? LD2(list, X16) : ST2(list, X16);
                if constexpr (sizeof...(I) == 3) load ? LD3(list, X16) : ST3(list, X16);
                if constexpr (sizeof...(I) == 4) load ? LD4(list, X16) : ST4(list, X16);
            };
            if (t.single)
                access(List(Element(I, t.lane)...));
            else
                access(regs);
        };
        switch (count) {
        case 1: transfer(std::make_integer_sequence<int, 1>{}); break;
        case 2: transfer(std::make_integer_sequence<int, 2>{}); break;
        case 3: transfer(std::make_integer_sequence<int, 3>{}); break;
        case 4: transfer(std::make_integer_sequence<int, 4>{}); break;
        }
        if (load) {
            for (unsigned i = 0; i < count; ++i)
                STR(V(i), X19, Offset(first + i * t.stride));
            if (!q && t.replicate && t.registers == 2) {
                const auto second = Bind<DReg>(2 * (first + 1), false);
                FMOV(second, D0);
                STR(second, X19, Offset(first + 1));
            }
        }
    }

    template <typename V>
    void StructureWidth(const NeonTransfer& t, bool load, unsigned first) {
        if (t.bytes == 1)
            Structures<V, Bytes<V>, BElem>(t, load, first);
        else if (t.bytes == 2)
            Structures<V, Halves<V>, HElem>(t, load, first);
        else
            Structures<V, Words<V>, SElem>(t, load, first);
    }

    template <typename V>
    void Consecutive(unsigned d, unsigned count, bool load, unsigned offset) {
        constexpr unsigned step = std::is_same_v<V, QReg> ? 2 : 1;
        const auto r = Bind<V>(2 * d, !load);
        if (count == 2) {
            const auto s = Bind<V>(2 * (d + step), !load);
            if (load) {
                LDP(r, s, X16, offset);
                if (Offset(d) <= 63 * 8 * step)
                    STP(r, s, X19, Offset(d));
                else {
                    STR(r, X19, Offset(d));
                    STR(s, X19, Offset(d + step));
                }
            } else
                STP(r, s, X16, offset);
        } else if (load) {
            LDR(r, X16, offset);
            STR(r, X19, Offset(d));
        } else
            STR(r, X16, offset);
    }

    bool NeonMemory(std::uint32_t w, Forward& slow) {
        NeonTransfer t;
        if (!DecodeNeonTransfer(w, t)) return false;
        const bool load = Bit(w, 21);
        const WReg base(Bits(w, 19, 16));
        const unsigned size = t.Size(), rm = w & 15;
        LSR(W16, base, AddressSpace::kPageBits);
        LDR(X16, load ? X20 : X21, X16, IndexExt::LSL, 3);
        // A transfer spans at most 32 bytes. Bit 12 toggles on every crossing,
        // including wraparound at 4 GiB. Only an explicit qualifier requires alignment.
        if (t.alignment > 1) {
            AND(W17, base, t.alignment - 1);
            CBNZ(W17, slow);
        }
        if (size > t.alignment) {
            ADD(W17, base, size - 1);
            EOR(W17, W17, base);
            TBNZ(W17, AddressSpace::kPageBits, slow);
        }
        CBZ(X16, slow);
        ADD(X16, X16, base.toX());
        if (!t.single && t.structures == 1) {
            const auto pairs = (t.d & 1) ? 0 : t.registers / 2;
            if (pairs) Consecutive<QReg>(t.d, pairs, load, 0);
            for (unsigned i = pairs * 2; i < t.registers; i += 2)
                Consecutive<DReg>(t.d + i, std::min(2U, t.registers - i), load, 8 * i);
        } else if (t.registers == 2 && !(t.d & 1)) {
            StructureWidth<QReg>(t, load, t.d);
        } else {
            StructureWidth<DReg>(t, load, t.d);
            if (!t.single && t.registers == 2) {
                ADD(X16, X16, 16);
                StructureWidth<DReg>(t, load, t.d + 1);
            }
        }
        if (rm == 13)
            ADD(base, base, size);
        else if (rm != 15)
            ADD(base, base, WReg(rm));
        return true;
    }

    static bool NeedsNeonMode(NeonOp op) {
        using enum NeonOp;
        return (op >= FAdd && op <= FPMin) || (op >= FGtZ && op <= FLtZ) || op == FromFixed || op == ToFixed;
    }

    template <typename V>
    void Float(const NeonFields& f, int dest, int left, int right, unsigned lane) {
        using enum NeonOp;
        using S = Words<V>;
        const S d(dest), n(left), m(right);
        switch (f.op) {
        case FAdd: FADD(d, n, m); break;
        case FSub: FSUB(d, n, m); break;
        case FPAdd: FADDP(d, n, m); break;
        case FAbd: FABD(d, n, m); break;
        case FMla:
        case FMls:
        case FMul: {
            // DN canonicalizes either NaN. Round the product (including signed
            // flush-to-zero) before the second rounding at addition/subtraction.
            const S product = f.op == FMul ? d : S(31);
            if (f.scalar)
                FMUL(product, n, SElem(right, lane));
            else
                FMUL(product, n, m);
            if (f.op == FMla) FADD(d, d, product);
            if (f.op == FMls) FSUB(d, d, product);
            break;
        }
        case FEq: FCMEQ(d, n, m); break;
        case FGe: FCMGE(d, n, m); break;
        case FGt: FCMGT(d, n, m); break;
        case FACge: FACGE(d, n, m); break;
        case FACgt: FACGT(d, n, m); break;
        case FMax: FMAX(d, n, m); break;
        case FMin: FMIN(d, n, m); break;
        case FPMax: FMAXP(d, n, m); break;
        case FPMin: FMINP(d, n, m); break;
        case FGtZ: FCMGT(d, m, 0.0); break;
        case FGeZ: FCMGE(d, m, 0.0); break;
        case FEqZ: FCMEQ(d, m, 0.0); break;
        case FLeZ: FCMLE(d, m, 0.0); break;
        case FLtZ: FCMLT(d, m, 0.0); break;
        case FAbs: FABS(d, m); break;
        case FNeg: FNEG(d, m); break;
        case FromFixed:
            if (f.shift)
                f.u ? UCVTF(d, m, f.shift) : SCVTF(d, m, f.shift);
            else
                f.u ? UCVTF(d, m) : SCVTF(d, m);
            break;
        case ToFixed:
            if (f.shift)
                f.u ? FCVTZU(d, m, f.shift) : FCVTZS(d, m, f.shift);
            else
                f.u ? FCVTZU(d, m) : FCVTZS(d, m);
            break;
        default: break;
        }
    }

    template <typename V>
    void Immediate(const NeonFields& f, std::uint32_t w, int dest) {
        const unsigned value = Bit(w, 24) * 128 + Bits(w, 18, 16) * 16 + (w & 15);
        const unsigned mode = Bits(w, 11, 8);
        const bool invert = Bit(w, 5);
        const Words<V> d(dest);
        if (mode < 12) {
            const auto shifted = [&](auto reg, unsigned shift) {
                if (f.op == NeonOp::OrrImm)
                    ORR(reg, value, LslSymbol::LSL, shift);
                else if (f.op == NeonOp::BicImm)
                    BIC(reg, value, LslSymbol::LSL, shift);
                else if (invert)
                    MVNI(reg, value, LslSymbol::LSL, shift);
                else
                    MOVI(reg, value, LslSymbol::LSL, shift);
            };
            if (mode < 8)
                shifted(d, 8 * (mode >> 1));
            else
                shifted(Halves<V>(dest), 8 * ((mode >> 1) & 1));
        } else if (mode < 14) {
            const auto shift = 8 * (mode - 11);
            if (invert)
                MVNI(d, value, MslSymbol::MSL, shift);
            else
                MOVI(d, value, MslSymbol::MSL, shift);
        } else if (mode == 15)
            FMOV(d, FImm8(value));
        else if (invert)
            MOVI(Longs<V>(dest), RepImm(value));
        else
            MOVI(Bytes<V>(dest), value);
    }

    template <typename V, typename T>
    void Integer(const NeonFields& f, T d, T n, T m) {
        using enum NeonOp;
        switch (f.op) {
        case Add: ADD(d, n, m); return;
        case Sub: SUB(d, n, m); return;
        case Shl: return f.u ? USHL(d, m, n) : SSHL(d, m, n);
        case RShl: return f.u ? URSHL(d, m, n) : SRSHL(d, m, n);
        case Shr: return f.u ? USHR(d, m, f.shift) : SSHR(d, m, f.shift);
        case Sra: return f.u ? USRA(d, m, f.shift) : SSRA(d, m, f.shift);
        case RShr: return f.u ? URSHR(d, m, f.shift) : SRSHR(d, m, f.shift);
        case RSra: return f.u ? URSRA(d, m, f.shift) : SRSRA(d, m, f.shift);
        case Sri: return SRI(d, m, f.shift);
        case ShlImm: return SHL(d, m, f.shift);
        case Sli: return SLI(d, m, f.shift);
        default: break;
        }
        if constexpr (!std::is_same_v<T, DReg> && !std::is_same_v<T, VReg_2D>) {
            switch (f.op) {
            case HAdd: return f.u ? UHADD(d, n, m) : SHADD(d, n, m);
            case RHAdd: return f.u ? URHADD(d, n, m) : SRHADD(d, n, m);
            case HSub: return f.u ? UHSUB(d, n, m) : SHSUB(d, n, m);
            case Max: return f.u ? UMAX(d, n, m) : SMAX(d, n, m);
            case Min: return f.u ? UMIN(d, n, m) : SMIN(d, n, m);
            case PMax: return f.u ? UMAXP(d, n, m) : SMAXP(d, n, m);
            case PMin: return f.u ? UMINP(d, n, m) : SMINP(d, n, m);
            case PAdd: return ADDP(d, n, m);
            case Abd: return f.u ? UABD(d, n, m) : SABD(d, n, m);
            case Aba: return f.u ? UABA(d, n, m) : SABA(d, n, m);
            case Mul: return MUL(d, n, m);
            case Mla: return MLA(d, n, m);
            case Mls: return MLS(d, n, m);
            case Gt: return f.u ? CMHI(d, n, m) : CMGT(d, n, m);
            case Ge: return f.u ? CMHS(d, n, m) : CMGE(d, n, m);
            case Eq: return CMEQ(d, n, m);
            case Test: return CMTST(d, n, m);
            case GtZ: return CMGT(d, m, 0);
            case GeZ: return CMGE(d, m, 0);
            case EqZ: return CMEQ(d, m, 0);
            case LeZ: return CMLE(d, m, 0);
            case LtZ: return CMLT(d, m, 0);
            case Abs: return ABS(d, m);
            case Neg: return NEG(d, m);
            case Cls: return CLS(d, m);
            case Clz: return CLZ(d, m);
            case Zip:
            case Uzp:
            case Trn: {
                const T tmp(31);
                if (f.op == Zip) {
                    ZIP1(tmp, d, m);
                    ZIP2(m, d, m);
                }
                if (f.op == Uzp) {
                    UZP1(tmp, d, m);
                    UZP2(m, d, m);
                }
                if (f.op == Trn) {
                    TRN1(tmp, d, m);
                    TRN2(m, d, m);
                }
                MOV(Bytes<V>(d.index()), Bytes<V>(31));
                return;
            }
            default: break;
            }
        }
    }

    template <typename Narrow, typename Wide>
    void Resize(const NeonFields& f) {
        using enum NeonOp;
        if (f.op == MovN || f.op == ShrN || f.op == AddHN || f.op == SubHN) {
            const Wide m(Bind<QReg>(2 * f.m, true).index());
            const Wide n((f.op == AddHN || f.op == SubHN) ? Bind<QReg>(2 * f.n, true).index() : 0);
            const auto dest = Bind<DReg>(2 * f.d, false);
            const Narrow d(dest.index());
            if (f.op == MovN)
                XTN(d, m);
            else if (f.op == AddHN)
                f.u ? RADDHN(d, n, m) : ADDHN(d, n, m);
            else if (f.op == SubHN)
                f.u ? RSUBHN(d, n, m) : SUBHN(d, n, m);
            else if (f.round)
                RSHRN(d, m, f.shift);
            else
                SHRN(d, m, f.shift);
            STR(dest, X19, Offset(f.d));
            return;
        }

        // A narrow operand may alias either half of the wide accumulator
        // or the wide first addend. Keep those words in the same Q view.
        const bool wide = f.op == AddW || f.op == SubW;
        const bool accumulate = f.op == Mlal || f.op == Mlsl || f.op == Abal;
        const auto source = [&](unsigned reg, int tmp) -> int {
            if ((!accumulate || reg / 2 != f.d / 2) && (!wide || reg / 2 != f.n / 2))
                return Bind<DReg>(reg * 2, true).index();
            const auto pair = Bind<QReg>(4 * (reg / 2), true);
            if (!(reg & 1)) return pair.index();
            DUP(DReg(tmp), DElem(pair.index(), 1));
            return tmp;
        };
        const auto right = source(f.m, 29);
        const int left = f.op == Shll ? 0 : wide ? Bind<QReg>(2 * f.n, true).index() : source(f.n, 30);
        if (f.scalar) {
            if (f.bits == 16)
                DUP(VReg_4H(31), HElem(right, f.shift));
            else
                DUP(VReg_2S(31), SElem(right, f.shift));
        }
        const auto dest = Bind<QReg>(2 * f.d, accumulate);
        const Narrow n(left), m(f.scalar ? 31 : right);
        const Wide d(dest.index());
        switch (f.op) {
        case Shll:
            if (f.shift == f.bits)
                SHLL(d, m, f.bits);
            else if (f.u)
                USHLL(d, m, f.shift);
            else
                SSHLL(d, m, f.shift);
            break;
        case AddL: f.u ? UADDL(d, n, m) : SADDL(d, n, m); break;
        case SubL: f.u ? USUBL(d, n, m) : SSUBL(d, n, m); break;
        case AddW: f.u ? UADDW(d, Wide(left), m) : SADDW(d, Wide(left), m); break;
        case SubW: f.u ? USUBW(d, Wide(left), m) : SSUBW(d, Wide(left), m); break;
        case Mull: f.u ? UMULL(d, n, m) : SMULL(d, n, m); break;
        case Mlal: f.u ? UMLAL(d, n, m) : SMLAL(d, n, m); break;
        case Mlsl: f.u ? UMLSL(d, n, m) : SMLSL(d, n, m); break;
        case Abdl: f.u ? UABDL(d, n, m) : SABDL(d, n, m); break;
        case Abal: f.u ? UABAL(d, n, m) : SABAL(d, n, m); break;
        default: break;
        }
        STR(dest, X19, Offset(f.d));
    }

    template <typename V>
    void PairwiseLong(const NeonFields& f) {
        const auto m = Bind<V>(2 * f.m, true);
        const auto d = Bind<V>(2 * f.d, f.op == NeonOp::PadAL);
        const auto pair = [&](auto out, auto in) {
            if (f.op == NeonOp::PadAL)
                f.u ? UADALP(out, in) : SADALP(out, in);
            else
                f.u ? UADDLP(out, in) : SADDLP(out, in);
        };
        if (f.bits == 8)
            pair(Halves<V>(d.index()), Bytes<V>(m.index()));
        else if (f.bits == 16)
            pair(Words<V>(d.index()), Halves<V>(m.index()));
        else if constexpr (std::is_same_v<V, QReg>)
            pair(VReg_2D(d.index()), VReg_4S(m.index()));
        else
            pair(VReg_1D(d.index()), VReg_2S(m.index()));
        STR(d, X19, Offset(f.d));
    }

    template <typename V>
    void SameWidth(const NeonFields& f, std::uint32_t w) {
        using enum NeonOp;
        using B = Bytes<V>;
        using H = Halves<V>;
        using S = Words<V>;
        const auto op = f.op;
        const bool pair = op >= Swp && op <= Zip;
        const bool acc = pair || op == Mla || op == Mls || op == Aba || op == FMla || op == FMls || op == Bsl ||
                         op == BitInsert || op == Bif || op == Sra || op == RSra || op == Sri || op == Sli ||
                         op == OrrImm || op == BicImm;
        const bool binary = op <= Bif || op == Ext || (op >= FAdd && op <= FPMin);
        // Bind a scalar through the same view as the vector. This also covers
        // a scalar in the high half of an overlapping Q accumulator.
        const bool high = std::is_same_v<V, QReg> && (f.scalar || op == Dup) && (f.m & 1);
        const unsigned lane = f.shift + (high ? 64 / f.bits : 0);
        const int right = (op >= Imm && op <= BicImm) ? 0 : Bind<V>(2 * (f.m - high), true).index();
        const int left = binary ? Bind<V>(2 * f.n, true).index() : 0;
        const auto dest = Bind<V>(2 * f.d, acc);
        const int out = dest.index();
        const B d(out), n(left), m(right);
        switch (op) {
        case And: AND(d, n, m); break;
        case Bic: BIC(d, n, m); break;
        case Orr: ORR(d, n, m); break;
        case Orn: ORN(d, n, m); break;
        case Eor: EOR(d, n, m); break;
        case Bsl: BSL(d, n, m); break;
        case BitInsert: BIT(d, n, m); break;
        case Bif: BIF(d, n, m); break;
        case Mvn: MVN(d, m); break;
        case Cnt: CNT(d, m); break;
        case Ext: EXT(d, n, m, f.shift); break;
        case Swp:
            MOV(B(31), d);
            MOV(d, m);
            MOV(m, B(31));
            break;
        case Rev:
            if (f.shift == 16)
                REV16(d, m);
            else if (f.shift == 32) {
                if (f.bits == 8)
                    REV32(d, m);
                else
                    REV32(H(out), H(right));
            } else if (f.bits == 8)
                REV64(d, m);
            else if (f.bits == 16)
                REV64(H(out), H(right));
            else
                REV64(S(out), S(right));
            break;
        case Dup:
            if (f.bits == 8)
                DUP(d, BElem(right, lane));
            else if (f.bits == 16)
                DUP(H(out), HElem(right, lane));
            else
                DUP(S(out), SElem(right, lane));
            break;
        case Imm:
        case OrrImm:
        case BicImm: Immediate<V>(f, w, out); break;
        default:
            if (op >= FAdd)
                Float<V>(f, out, left, right, lane);
            else {
                int source = right;
                if (f.scalar) {
                    // A64 indexed halfword multiplies only reach V0..V15.
                    if (f.bits == 16)
                        DUP(H(31), HElem(right, lane));
                    else
                        DUP(S(31), SElem(right, lane));
                    source = 31;
                }
                const auto emit = [&]<typename T>() { Integer<V>(f, T(out), T(left), T(source)); };
                if (f.bits == 8)
                    emit.template operator()<B>();
                else if (f.bits == 16)
                    emit.template operator()<H>();
                else if (f.bits == 32)
                    emit.template operator()<S>();
                else
                    emit.template operator()<Longs<V>>();
            }
            break;
        }
        STR(dest, X19, Offset(f.d));
        if (pair) STR(V(right), X19, Offset(f.m));
    }

    bool Neon(const NeonFields& f, std::uint32_t w) {
        using enum NeonOp;
        const auto op = f.op;
        if (op == PadDL || op == PadAL) {
            if (f.bits * f.count == 64)
                PairwiseLong<QReg>(f);
            else
                PairwiseLong<DReg>(f);
            return true;
        }
        if (op == Shll || op == MovN || op == ShrN || (op >= AddL && op <= Mlal) || op == Mlsl || op == Mull) {
            if (f.bits == 8)
                Resize<VReg_8B, VReg_8H>(f);
            else if (f.bits == 16)
                Resize<VReg_4H, VReg_4S>(f);
            else
                Resize<VReg_2S, VReg_2D>(f);
            return true;
        }
        // Explicitly admit only the same-width operations handled above.
        const bool supported = op == HAdd || op == RHAdd || op == HSub || op == Gt || op == Ge || op == Shl ||
                               op == RShl || (op >= Max && op <= Mul) || op == PMax || op == PMin ||
                               (op >= PAdd && op <= Bif) || (op >= Shr && op <= Sli) || op == Rev ||
                               (op >= Cls && op <= Mvn) || (op >= GtZ && op <= Zip) || op == Ext ||
                               (op >= Dup && op <= BicImm) || NeedsNeonMode(op) || op == FAbs || op == FNeg;
        if (!supported) return false;
        if (f.count * f.bits == 128)
            SameWidth<QReg>(f, w);
        else
            SameWidth<DReg>(f, w);
        return true;
    }
};
}  // namespace fastarm::jit::arm64
