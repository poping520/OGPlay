#include "neon.h"

#include "int128.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cstdlib>

namespace fastarm {

bool DecodeNeonTransfer(std::uint32_t w, NeonTransfer& t) {
    const auto type = Bits(w, 11, 8), size = Bits(w, 7, 6), align = Bits(w, 5, 4);
    t = {.d = Bits(w, 15, 12) + 16 * Bit(w, 22),
         .structures = (type & 3) + 1,
         .registers = 1,
         .stride = 1,
         .bytes = 1U << size,
         .alignment = 1,
         .lane = 0,
         .single = Bit(w, 23),
         .replicate = false};
    if (Bits(w, 19, 16) == 15) return false;
    if (!t.single) {
        static constexpr unsigned counts[] = {4, 4, 1, 2, 3, 3, 1, 1, 2, 2, 1};
        static constexpr unsigned regs[] = {1, 1, 4, 2, 1, 1, 3, 1, 1, 1, 2};
        if (type > 10) return false;
        t.structures = counts[type];
        t.registers = regs[type];
        t.stride = 1 + (type & 1);
        if (align) t.alignment = 4 << align;
        if ((size == 3 && t.structures != 1) || t.Size() % t.alignment) return false;
    } else if (type >= 12) {
        const bool a = Bit(w, 4);
        if (!Bit(w, 21) || (size == 3 && (t.structures != 4 || !a)) ||
            (a && (t.structures == 3 || (t.structures == 1 && !size))))
            return false;
        t.replicate = true;
        t.stride = 1 + Bit(w, 5);
        if (t.structures == 1) t.registers = t.stride;
        t.bytes = 1U << std::min(size, 2U);
        if (a) t.alignment = t.structures == 4 && size == 2 ? 8 : t.Size();
    } else {
        const auto z = type >> 2;
        const auto a = align & (z == 2 ? 3 : 1);
        t.bytes = 1U << z;
        t.lane = Bits(w, 7, 5 + z);
        if (z && Bit(w, 4 + z)) t.stride = 2;
        if (t.structures == 1 && (Bit(w, 4 + z) || (z == 2 && a != 0 && a != 3))) return false;
        if ((t.structures == 2 && a >= 2) || (t.structures == 3 && a) || (t.structures == 4 && a == 3)) return false;
        if (a) t.alignment = t.structures == 4 && z == 2 ? 4U << a : t.Size();
    }
    return t.d + (t.structures - 1) * t.stride + t.registers <= 32;
}

bool NeonMove(VfpState& file, std::uint32_t w, std::uint32_t& core) {
    const unsigned d = Bits(w, 19, 16) + 16 * Bit(w, 7);
    const bool load = Bit(w, 20), b = Bit(w, 22), h = Bit(w, 5), u = Bit(w, 23);
    const unsigned size = b ? 1 : h ? 2 : 4;
    auto* reg = reinterpret_cast<std::uint8_t*>(file.regs.data()) + 8 * d;
    if (!load && u) {
        const bool q = Bit(w, 21);
        if (Bit(w, 6) || (b && h) || (q && (d & 1))) return false;
        for (unsigned i = 0; i < (q ? 16U : 8U); i += size)
            std::memcpy(reg + i, &core, size);
    } else {
        if (!b && !h && (u || Bit(w, 6))) return false;
        auto* lane = reg + 4 * Bit(w, 21) + 2 * Bit(w, 6) + (b ? h : 0);
        if (load) {
            core = 0;
            std::memcpy(&core, lane, size);
            if (!u) core = static_cast<std::int32_t>(core << (32 - size * 8)) >> (32 - size * 8);
        } else
            std::memcpy(lane, &core, size);
    }
    return true;
}

namespace {
using enum NeonOp;
using U64 = std::uint64_t;
using I128 = detail::Int128;

bool Immediate(NeonFields& f, unsigned mode, unsigned value, bool invert) {
    if (mode == 15 && invert) return false;
    f.op = mode < 12 && (mode & 1) ? (invert ? BicImm : OrrImm) : Imm;
    f.bits = 64;
    std::uint32_t v = value;
    if (mode < 8)
        v <<= 8 * (mode >> 1);
    else if (mode < 12)
        v = (v * 0x10001) << (8 * ((mode >> 1) & 1));
    else if (mode == 12)
        v = v << 8 | 255;
    else if (mode == 13)
        v = v << 16 | 65535;
    else if (mode == 14) {
        if (invert) {
            for (unsigned i = 0; i < 8; i++)
                if (Bit(v, i)) f.immediate |= U64{255} << (8 * i);
            return true;
        }
        v *= 0x01010101;
    } else
        v = (v >> 7) << 31 | (Bit(v, 6) ? 0x3E000000 : 0x40000000) | (v & 63) << 19;
    if (invert && f.op == Imm) v = ~v;
    f.immediate = v | U64{v} << 32;
    return true;
}

// Three registers of the same length. code combines opcode[11:8] and bit 4.
bool Same(NeonFields& f, unsigned code, unsigned z, bool q) {
    if (q && ((f.d | f.n | f.m) & 1)) return false;
    const bool u = f.u;
    if (code == 3) {
        constexpr NeonOp logical[] = {And, Bic, Orr, Orn, Eor, Bsl, BitInsert, Bif};
        f.op = logical[4 * u + z];
        f.bits = 64;
        return true;
    }
    if (code < 24) {
        const NeonOp table[] = {HAdd,
                                QAdd,
                                RHAdd,
                                Invalid,
                                HSub,
                                QSub,
                                Gt,
                                Ge,
                                Shl,
                                QShl,
                                RShl,
                                QRShl,
                                Max,
                                Min,
                                Abd,
                                Aba,
                                u ? Sub : Add,
                                u ? Eq : Test,
                                u ? Mls : Mla,
                                u ? PMul : Mul,
                                PMax,
                                PMin,
                                u ? QRDMulH : QDMulH,
                                u ? Invalid : PAdd};
        if (z == 3 && code != 1 && code != 5 && (code < 8 || code > 11) && code != 16) return false;
        if ((code == 19 && u && z != 0) || (code == 22 && !z) || (q && (code == 20 || code == 21 || code == 23)))
            return false;
        f.op = table[code];
        return f.op != Invalid;
    }
    if (code < 26 || (z & 1)) return false;  // no VFPv4 or half arithmetic
    const NeonOp table[][4] = {{FAdd, FSub, FPAdd, FAbd},  {FMla, FMls, FMul, Invalid},
                               {FEq, Invalid, FGe, FGt},   {Invalid, Invalid, FACge, FACgt},
                               {FMax, FMin, FPMax, FPMin}, {Recps, Rsqrts, Invalid, Invalid}};
    f.op = table[code - 26][2 * u + (z >> 1)];
    f.bits = 32;
    return f.op != Invalid && !(q && (f.op == FPAdd || f.op == FPMin || f.op == FPMax));
}

// Two registers, miscellaneous. In narrowing forms Q is part of the opcode.
bool Misc(NeonFields& f, unsigned op, unsigned z, bool& q) {
    f.bits = 8 << z;
    if (z == 3) return false;
    if (op >= 36 && op <= 38) {
        if (op == 38) {
            if (q || (f.d & 1)) return false;
            f.op = Shll;
            f.shift = f.bits;
            q = false;
        } else {
            if (f.m & 1) return false;
            f.op = op == 36 ? (q ? QMovUN : MovN) : QMovN;
            f.u = q;
            q = false;
        }
        return true;
    }
    if (op == 44 || op == 46) {
        if (q || z != 1 || ((op == 44 ? f.m : f.d) & 1)) return false;
        f.op = op == 44 ? ToHalf : FromHalf;
        return true;
    }
    if (q && ((f.d | f.m) & 1)) return false;
    f.u = op & 1;
    if (op <= 2) {
        f.op = Rev;
        f.shift = 64 >> op;
        return f.bits < f.shift;
    }
    if (op < 16) {
        constexpr NeonOp ops[] = {Invalid, PadDL, PadDL, Invalid, Invalid, Cls, Clz,
                                  Cnt,     Mvn,   PadAL, PadAL,   QAbs,    QNeg};
        f.op = ops[op - 3];
        return f.op != Invalid && ((op != 10 && op != 11) || z == 0);
    }
    if (op < 32) {
        constexpr NeonOp ops[] = {GtZ,  GeZ,  EqZ,  LeZ,  LtZ,  Invalid, Abs,  Neg,
                                  FGtZ, FGeZ, FEqZ, FLeZ, FLtZ, Invalid, FAbs, FNeg};
        f.op = ops[op - 16];
        return f.op != Invalid && (op < 24 || z == 2);
    }
    if (op <= 35) {
        constexpr NeonOp ops[] = {Swp, Trn, Uzp, Zip};
        f.op = ops[op - 32];
        return f.d != f.m && (op != 32 || z == 0) && !(op >= 34 && z == 2 && !q);
    }
    if (op < 56 || z != 2) return false;
    constexpr NeonOp ops[] = {Recpe, Rsqrte, FRecpe, FRsqrte, FromFixed, FromFixed, ToFixed, ToFixed};
    f.op = ops[op - 56];
    return true;
}

bool DecodeFields(std::uint32_t w, NeonFields& f, bool& q) {
    const unsigned z = Bits(w, 21, 20), op = Bits(w, 11, 8);
    f.d = Bits(w, 15, 12) + 16 * Bit(w, 22);
    f.n = Bits(w, 19, 16) + 16 * Bit(w, 7);
    f.m = Bits(w, 3, 0) + 16 * Bit(w, 5);
    f.bits = 8 << z;
    q = Bit(w, 6);
    const bool u = f.u = Bit(w, 24);
    if (!Bit(w, 23)) return Same(f, op * 2 + Bit(w, 4), z, q);
    if (Bit(w, 4)) {
        const unsigned imm = Bits(w, 21, 16) + 64 * Bit(w, 7);
        if (imm < 8) return !(q && (f.d & 1)) && Immediate(f, op, 128 * u + 16 * imm + (w & 15), Bit(w, 5));
        f.bits = std::bit_floor(imm);
        f.shift = 2 * f.bits - imm;
        if (op < 8) {
            if ((!u && (op == 4 || op == 6)) || (q && ((f.d | f.m) & 1))) return false;
            const NeonOp ops[] = {Shr, Sra, RShr, RSra, Sri, u ? Sli : ShlImm, QShlu, QShlImm};
            f.op = ops[op];
            if (op >= 5) f.shift = imm - f.bits;
            return true;
        }
        if (f.bits == 64) return false;
        if (op <= 9) {
            f.op = op == 9 ? QShrN : u ? QShruN : ShrN;
            f.round = q;
            q = false;
            return !(f.m & 1);
        }
        if (op == 10) {
            f.op = Shll;
            f.shift = imm - f.bits;
            return !q && !(f.d & 1);
        }
        f.op = op == 14 ? FromFixed : ToFixed;
        return op >= 14 && f.bits == 32 && !(q && ((f.d | f.m) & 1));
    }
    if (z == 3) {
        if (!u) {
            f.op = Ext;
            f.bits = 8;
            f.shift = op;
            return q ? !((f.d | f.n | f.m) & 1) : op < 8;
        }
        if (op < 8) return Misc(f, Bits(w, 17, 16) * 16 + Bits(w, 11, 7), Bits(w, 19, 18), q);
        if (op < 12) {
            f.op = q ? Tbx : Tbl;
            q = false;
            f.bits = 8;
            f.shift = (op - 7) * 8;
            return f.n + op - 7 <= 32;
        }
        const unsigned imm = f.n & 15;
        if (op != 12 || Bit(w, 7) || !(imm & 7) || (q && (f.d & 1))) return false;
        f.op = Dup;
        f.bits = 8 << std::countr_zero(imm);
        f.shift = imm >> (std::countr_zero(imm) + 1);
        return true;
    }
    if (q) {  // Vector by scalar: Q is encoded in U for same-length operations.
        if (!z || op > 13) return false;
        constexpr NeonOp ops[] = {Mla,    FMla, Mlal, QDMlal, Mls,    FMls,   Mlsl,
                                  QDMlsl, Mul,  FMul, Mull,   QDMull, QDMulH, QRDMulH};
        f.op = ops[op];
        f.scalar = true;
        f.shift = f.m >> (2 + z);
        f.m &= (1U << (2 + z)) - 1;
        if ((op & 2) == 0) {
            q = u;
            return (!(op & 1) || op == 13 || z == 2) && !(q && ((f.d | f.n) & 1));
        }
        q = false;
        return !(f.d & 1) && (!(op & 1) || !u);
    }
    // Three registers of different lengths.
    if (op >= 15) return false;
    constexpr NeonOp ops[] = {AddL, AddW,   SubL, SubW,   AddHN, Abal,   SubHN, Abdl,
                              Mlal, QDMlal, Mlsl, QDMlsl, Mull,  QDMull, PMull};
    f.op = ops[op];
    if (op == 4 || op == 6) return !((f.n | f.m) & 1);
    if ((f.d & 1) || ((op == 1 || op == 3) && (f.n & 1))) return false;
    if (op >= 9 && (op & 1)) return !u && z != 0;
    return op != 14 || (!u && z == 0);
}
}  // namespace

NeonFields DecodeNeon(std::uint32_t w) {
    NeonFields f;
    bool q;
    if (!DecodeFields(w, f, q)) return {};
    f.count = (q ? 128 : 64) / f.bits;
    if (f.op == PadDL || f.op == PadAL) f.count /= 2;
    return f;
}

namespace {
I128 Lane(const std::uint8_t* v, unsigned i, unsigned bits, bool u) {
    U64 value = 0;
    std::memcpy(&value, v + i * (bits / 8), bits / 8);
    return u ? I128(value) : I128(static_cast<std::int64_t>(value << (64 - bits)) >> (64 - bits));
}

I128 Sat(I128 x, unsigned bits, bool u, std::uint32_t& flags) {
    const I128 limit = I128{1} << (bits - !u);
    const auto result = std::clamp(x, u ? I128{0} : -limit, limit - 1);
    if (x != result) flags |= 1U << 27;
    return result;
}

I128 Shift(I128 x, int amount, unsigned bits, bool u, bool round, bool saturate, std::uint32_t& flags) {
    if (amount < 0) {
        if (amount < -int(bits)) return !round && x < 0 ? -1 : 0;
        return (x + (round ? (I128{1} << (-amount - 1)) : 0)) >> -amount;
    }
    if (unsigned(amount) >= bits) {
        if (!saturate || !x) return 0;
        amount = bits;
        x = x < 0 ? -1 : 1;
    }
    x <<= amount;
    return saturate ? Sat(x, bits, u, flags) : x;
}

I128 Product(I128 a, I128 b) {
    I128 product = 0;
    for (unsigned j = 0; j < 8; j++)
        if ((b >> j) & 1) product ^= (a & 255) << j;
    return product;
}

I128 Calculate(const NeonFields& f, unsigned i, const std::uint8_t* d, const std::uint8_t* n, const std::uint8_t* m,
               unsigned out_bits, std::uint32_t& flags) {
    const auto op = f.op;
    const unsigned b = f.bits, shift = f.shift;
    const bool u = f.u;
    const auto acc = Lane(d, i, out_bits, true);
    if (op == Ext) return i + shift < f.count ? n[i + shift] : m[i + shift - f.count];
    if (op == Tbl || op == Tbx) return m[i] < shift ? n[m[i]] : op == Tbl ? 0 : acc;
    if (op == Dup) return Lane(m, shift, b, true);
    if (op == Imm) return f.immediate;
    if (op == OrrImm) return acc | f.immediate;
    if (op == BicImm) return acc & ~f.immediate;
    if (op == Rev) return Lane(m, i ^ (shift / b - 1), b, true);
    if (op == PadDL || op == PadAL) return Lane(m, 2 * i, b, u) + Lane(m, 2 * i + 1, b, u) + (op == PadAL ? acc : 0);
    if (op == AddHN || op == SubHN) {
        const auto a = Lane(n, i, 2 * b, true), y = Lane(m, i, 2 * b, true);
        return (a + (op == AddHN ? y : -y) + (u ? (I128{1} << (b - 1)) : 0)) >> b;
    }
    if (op == ToHalf) return NeonFloat(f, 0, std::uint32_t(Lane(m, i, 32, true)), 0, flags);
    if ((op >= ShrN && op <= QShrN) || (op >= MovN && op <= QMovN)) {
        const bool uns = (op == QShrN || op == QMovN) && u;
        auto x = Lane(m, i, 2 * b, uns);
        if (shift) x = (x + (f.round ? (I128{1} << (shift - 1)) : 0)) >> shift;
        return op == MovN || op == ShrN ? x : Sat(x, b, uns || op == QShruN || op == QMovUN, flags);
    }

    const bool pair = op == PAdd || op == PMax || op == PMin || op == FPAdd || op == FPMax || op == FPMin;
    const bool unary = (op >= Shr && op <= Neg) || op == Recpe || op == Rsqrte || op >= FGtZ;
    const auto* p = i < f.count / 2 ? n : m;
    const bool sign = op == Abs || op == Neg || op == QAbs || op == QNeg || op == QShlu || op == QRDMulH ||
                      op == QDMulH || (op >= GtZ && op <= LtZ);
    const auto x = pair    ? Lane(p, 2 * i % f.count, b, u)
                   : unary ? 0
                           : Lane(n, i, (op == AddW || op == SubW) ? 2 * b : b, u && !sign);
    const auto y = pair ? Lane(p, 2 * i % f.count + 1, b, u) : Lane(m, f.scalar ? shift : i, b, u && !sign);
    const auto diff = x < y ? y - x : x - y;
    const auto mask = (I128{1} << b) - 1;
    if (op >= FAdd) return NeonFloat(f, std::uint32_t(x), std::uint32_t(y), std::uint32_t(acc), flags);
    switch (op) {
    case HAdd: return (x + y) >> 1;
    case RHAdd: return (x + y + 1) >> 1;
    case HSub: return (x - y) >> 1;
    case QAdd: return Sat(x + y, b, u, flags);
    case QSub: return Sat(x - y, b, u, flags);
    case Gt: return -int(x > y);
    case Ge: return -int(x >= y);
    case Shl:
    case QShl:
    case RShl:
    case QRShl:
        return Shift(y, static_cast<std::int8_t>(x), b, u, op == RShl || op == QRShl, op == QShl || op == QRShl, flags);
    case PMax:
    case Max: return std::max(x, y);
    case PMin:
    case Min: return std::min(x, y);
    case Abd:
    case Abdl: return diff;
    case Aba:
    case Abal: return acc + diff;
    case Add:
    case PAdd:
    case AddL:
    case AddW: return x + y;
    case Sub:
    case SubL:
    case SubW: return x - y;
    case Test: return -int((x & y) != 0);
    case Eq: return -int(x == y);
    case Mla:
    case Mlal: return acc + x * y;
    case Mls:
    case Mlsl: return acc - x * y;
    case Mul:
    case Mull: return x * y;
    case PMul:
    case PMull: return Product(x, y);
    case QDMulH:
    case QRDMulH: return Sat((2 * x * y + (op == QRDMulH ? (I128{1} << (b - 1)) : 0)) >> b, b, false, flags);
    case QDMull:
    case QDMlal:
    case QDMlsl: {
        auto prod = Sat(2 * x * y, 2 * b, false, flags);
        if (op == QDMull) return prod;
        return Sat(Lane(d, i, 2 * b, false) + (op == QDMlal ? prod : -prod), 2 * b, false, flags);
    }
    case And: return x & y;
    case Bic: return x & ~y;
    case Orr: return x | y;
    case Orn: return x | ~y;
    case Eor: return x ^ y;
    case Bsl: return (acc & x) | (~acc & y);
    case BitInsert: return (y & x) | (~y & acc);
    case Bif: return (~y & x) | (y & acc);
    case Shr:
    case Sra:
    case RShr:
    case RSra:
        return Shift(y, -int(shift), b, u, op == RShr || op == RSra, false, flags) +
               ((op == Sra || op == RSra) ? acc : 0);
    case Sri: return (acc & ~(mask >> shift)) | (y >> shift);
    case Sli: return (acc & ((I128{1} << shift) - 1)) | (y << shift);
    case Shll:
    case ShlImm: return y << shift;
    case QShlu:
    case QShlImm: return Sat(y << shift, b, u, flags);
    case Cls: return std::countl_zero(U64((y & (I128{1} << (b - 1)) ? ~y : y) & mask)) + b - 65;
    case Clz: return std::countl_zero(U64(y & mask)) + b - 64;
    case Cnt: return std::popcount(U64(y & mask));
    case Mvn: return ~y;
    case QAbs:
    case QNeg: return Sat((op == QAbs && y > 0) ? y : -y, b, false, flags);
    case Abs: return y < 0 ? -y : y;
    case Neg: return -y;
    case GtZ: return -int(y > 0);
    case GeZ: return -int(y >= 0);
    case EqZ: return -int(y == 0);
    case LeZ: return -int(y <= 0);
    case LtZ: return -int(y < 0);
    case Recpe:
    case Rsqrte: return NeonFloat(f, 0, std::uint32_t(y), 0, flags);
    default: std::abort();
    }
}
}  // namespace

bool ExecuteNeon(Context& ctx, std::uint32_t w) {
    const auto f = DecodeNeon(w);
    if (f.op == Invalid) return false;
    auto* file = reinterpret_cast<std::uint8_t*>(ctx.vfp.regs.data());
    auto* d = file + 8 * f.d;
    auto* n = file + 8 * f.n;
    auto* m = file + 8 * f.m;
    // Stage both results. A narrow source may alias either half of a wide destination.
    std::uint8_t result[32];
    if (f.op >= Swp && f.op <= Zip) {
        const unsigned bytes = f.bits / 8;
        for (unsigned i = 0; i < f.count * 2; i++) {
            unsigned from = i;
            switch (f.op) {
            case Swp: from = i ^ f.count; break;
            case Trn: from = (i % f.count & ~1U) + (i & 1) * f.count + i / f.count; break;
            case Zip: from = i / 2 + (i & 1) * f.count; break;
            case Uzp: from = (i % f.count) * 2 + i / f.count; break;
            default: break;
            }
            std::memcpy(result + i * bytes, (from < f.count ? d : m) + from % f.count * bytes, bytes);
        }
        std::memcpy(m, result + f.count * bytes, f.count * bytes);
        std::memcpy(d, result, f.count * bytes);
        return true;
    }
    const bool wide = (f.op >= AddL && f.op <= PMull && f.op != AddHN && f.op != SubHN) || f.op == Shll ||
                      f.op == FromHalf || f.op == PadDL || f.op == PadAL;
    const unsigned out = f.bits << unsigned(wide);
    for (unsigned i = 0; i < f.count; i++) {
        const U64 value = U64(Calculate(f, i, d, n, m, out, ctx.vfp.fpscr));
        std::memcpy(result + i * out / 8, &value, out / 8);
    }
    std::memcpy(d, result, f.count * out / 8);
    return true;
}
}  // namespace fastarm
