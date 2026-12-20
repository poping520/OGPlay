#include "decode.h"

#include "vfp.h"

#include <bit>

namespace fastarm {
namespace {

Class ClassifyData(std::uint32_t word) {
    const DataFields f(word);
    if (f.rd == 15 && f.s && !f.Compare()) return Class::Slow;
    if (f.register_shift) {
        if (f.rm == 15 || Bits(word, 11, 8) == 15 || (f.UsesRn() && f.rn == 15) || (!f.Compare() && f.rd == 15)) {
            return Class::Slow;
        }
    }
    if (f.Rrx() && f.s && f.Logical()) return Class::Slow;
    if (!f.immediate && f.rm == 15 && !f.PlainRegister()) return Class::Slow;
    if (f.UsesRn() && f.rn == 15) {
        const bool add = f.opcode == 4;
        const bool subtract_immediate = f.opcode == 2 && f.immediate;
        if (f.s || !(add || subtract_immediate) || (!f.immediate && f.rm == 15)) return Class::Slow;
    }
    return Class::DataProcessing;
}

Class ClassifySingle(std::uint32_t word, bool extra) {
    const bool p = Bit(word, 24);
    const bool w = Bit(word, 21);
    const bool load = Bit(word, 20);
    const unsigned rn = Bits(word, 19, 16);
    const unsigned rt = Bits(word, 15, 12);
    const bool register_offset = extra ? !Bit(word, 22) : Bit(word, 25);
    if (!p && w) return Class::Slow;
    const bool writeback = !p || w;
    if (writeback && (rn == 15 || rn == rt)) return Class::Slow;
    if (register_offset && Bits(word, 3, 0) == 15) return Class::Slow;
    if (rn == 15 && register_offset && !Bit(word, 23)) return Class::Slow;
    if (rt == 15 && (extra || !load || Bit(word, 22))) return Class::Slow;
    return extra ? Class::SingleExtra : Class::Single;
}

// Can HELPER run an instruction that has no dedicated translation? It cannot read pc, write pc or touch memory.
// Encodings that turn out to be unsupported are still reported precisely.
bool IsRegisterOnly(std::uint32_t word) {
    const unsigned group = Bits(word, 27, 25);
    if (word >> 28 == 15) return false;
    if (group == 3) return Bit(word, 4);
    if (group > 1) return false;
    if (group == 0 && Bit(word, 4) && Bit(word, 7)) return Bits(word, 6, 5) == 0 && !Bit(word, 24);
    if (Bits(word, 24, 23) == 2 && !Bit(word, 20)) {
        const unsigned op2 = Bits(word, 7, 4);
        return group == 1 || op2 == 0 || op2 == 5 || (op2 & 9) == 8;
    }
    const DataFields f(word);
    if (!f.Compare() && f.rd == 15) return false;
    return !(f.UsesRn() && f.rn == 15) && (f.immediate || f.rm != 15);
}

// Coprocessors 10 and 11. Encodings that the virtual Cortex-A9 does not have, or that are unpredictable, are refused.
Class ClassifyVfp(std::uint32_t word) {
    const unsigned rn = Bits(word, 19, 16);
    const unsigned rt = Bits(word, 15, 12);
    const bool load = Bit(word, 20);
    const bool wide = Bit(word, 8);
    const unsigned d = VfpWord(rt, Bit(word, 22), wide);
    if (!Bit(word, 25)) {
        const bool p = Bit(word, 24);
        const bool u = Bit(word, 23);
        const bool w = Bit(word, 21);
        if (p && !w) return Class::VfpSingle;
        if (!p && !u && !w) {
            if (Bits(word, 22, 21) != 2 || (word & 0xD0) != 0x10 || rt == 15 || rn == 15) return Class::Slow;
            if ((load && rt == rn) || (!wide && VfpWord(Bits(word, 3, 0), Bit(word, 5), false) == 31))
                return Class::Slow;
            return Class::VfpMovePair;
        }
        const unsigned count = Bits(word, 7, 0) & (wide ? ~1U : ~0U);
        if (p == u || count == 0 || count > 32 || d + count > (wide ? 64U : 32U) || (rn == 15 && w)) return Class::Slow;
        return Class::VfpMultiple;
    }
    if (!Bit(word, 4)) {
        const VfpOp op = DecodeVfpData(word).op;
        if (op == VfpOp::Unsupported) return Class::Slow;
        return op == VfpOp::Compare || op == VfpOp::CompareZero ? Class::VfpCompare : Class::VfpData;
    }
    if (Bits(word, 23, 21) == 7 && !wide) {
        if (rn != 1 || (word & 0xEF) != 0 || (rt == 15 && !load)) return Class::Slow;
        return rt == 15 ? Class::VfpFlags : Class::VfpControl;
    }
    const bool word_sized = Bits(word, 23, 22) == 0 && (wide || !Bit(word, 21));
    return word_sized && (word & 0x6F) == 0 && rt != 15 ? Class::VfpMove : Class::Slow;
}

constexpr bool IsVfpEncoding(std::uint32_t word) {
    return (word & 0x0C000E00) == 0x0C000A00 && Bits(word, 25, 24) != 3;
}

Class ClassifyCommon(std::uint32_t word) {
    const unsigned rd = Bits(word, 15, 12);
    const unsigned rm = Bits(word, 3, 0);
    switch (Bits(word, 27, 25)) {
    case 0:
        if (Bit(word, 4) && Bit(word, 7)) {
            const unsigned op = Bits(word, 24, 21);
            const unsigned kind = Bits(word, 6, 5);
            if (kind == 0) {
                const unsigned high = Bits(word, 19, 16);
                if (high == 15 || Bits(word, 11, 8) == 15 || rm == 15) return Class::Slow;
                if (op == 0 || (op == 1 && rd != 15)) return Class::Multiply;
                if (op == 3 && !Bit(word, 20) && rd != 15) return Class::Multiply;
                if (op >= 4 && op <= 7 && !Bit(word, 20) && rd != 15 && rd != high) return Class::MultiplyLong;
                return Class::Slow;
            }
            if (!Bit(word, 20) && kind != 1) {
                const unsigned rn = Bits(word, 19, 16);
                const bool writeback = !Bit(word, 24) || Bit(word, 21);
                if ((rd & 1) != 0 || rd == 14 || rn == 15 || (!Bit(word, 22) && rm == 15)) return Class::Slow;
                if (!Bit(word, 24) && Bit(word, 21)) return Class::Slow;
                return writeback && (rn == rd || rn == rd + 1) ? Class::Slow : Class::Dual;
            }
            return ClassifySingle(word, true);
        }
        if (Bits(word, 24, 23) == 2 && !Bit(word, 20)) {
            const unsigned op = Bits(word, 22, 21);
            const unsigned op2 = Bits(word, 7, 4);
            if (op == 1 && (op2 == 1 || op2 == 3) && rm != 15) return Class::BranchRegister;
            if (op == 3 && op2 == 1 && rm != 15 && rd != 15) return Class::Unary;
            const bool accumulates = op == 0 || (op == 1 && !Bit(word, 5));
            if ((op2 & 9) == 8 && op != 2 && rm != 15 && Bits(word, 11, 8) != 15 && Bits(word, 19, 16) != 15 &&
                (!accumulates || rd != 15)) {
                return Class::HalfMultiply;
            }
            return Class::Slow;
        }
        return ClassifyData(word);
    case 1: {
        const unsigned op = Bits(word, 24, 20);
        if (op == 0x10 || op == 0x14) return rd == 15 ? Class::Slow : Class::MoveWide;
        if (op == 0x12) return (word & 0x0FFFFF00) == 0x0320F000 ? Class::Nop : Class::Slow;
        if (op == 0x16) return Class::Slow;
        return ClassifyData(word);
    }
    case 2: return ClassifySingle(word, false);
    case 3: {
        if (!Bit(word, 4)) return ClassifySingle(word, false);
        const unsigned op1 = Bits(word, 24, 20);
        const unsigned op2 = Bits(word, 7, 5);
        if (op1 == 0x15 && op2 == 0 && rd == 15 && rm != 15 && Bits(word, 11, 8) != 15 && Bits(word, 19, 16) != 15) {
            return Class::HighMultiply;
        }
        if (rd == 15) return Class::Slow;
        const bool signed_field = op1 == 0x1A || op1 == 0x1B;
        const bool unsigned_field = op1 == 0x1E || op1 == 0x1F;
        if ((signed_field || unsigned_field) && (op2 & 3) == 2) {
            return rm != 15 && Bits(word, 11, 7) + Bits(word, 20, 16) < 32 ? Class::ExtractField : Class::Slow;
        }
        if ((op1 == 0x1C || op1 == 0x1D) && (op2 & 3) == 0) {
            return Bits(word, 20, 16) >= Bits(word, 11, 7) ? Class::InsertField : Class::Slow;
        }
        if (rm == 15) return Class::Slow;
        if ((op2 & 1) == 0) {
            if (op1 == 0x08) return Bits(word, 19, 16) == 15 ? Class::Slow : Class::Pack;
            if (op1 == 0x0A || op1 == 0x0B || op1 == 0x0E || op1 == 0x0F) return Class::Saturate;
        }
        if (op2 == 3 && Bits(word, 9, 8) == 0 && (op1 == 0x0A || op1 == 0x0B || op1 == 0x0E || op1 == 0x0F)) {
            return Class::Extend;
        }
        const bool reverse = (op1 == 0x0B || op1 == 0x0F) && (op2 == 1 || op2 == 5);
        return reverse && (word & 0x000F0F00) == 0x000F0F00 ? Class::Unary : Class::Slow;
    }
    case 4: {
        const unsigned rn = Bits(word, 19, 16);
        const std::uint32_t list = Bits(word, 15, 0);
        const bool w = Bit(word, 21);
        if (Bit(word, 22) || rn == 15 || list == 0) return Class::Slow;
        if (Bit(word, 20)) return w && Bit(list, rn) ? Class::Slow : Class::Multiple;
        if (Bit(list, 15) || (w && Bit(list, rn) && (list & ((1U << rn) - 1)) != 0)) return Class::Slow;
        return Class::Multiple;
    }
    case 5: return Class::Branch;
    default: return IsVfpEncoding(word) ? ClassifyVfp(word) : Class::Slow;
    }
}

Class ClassifyWord(std::uint32_t word) {
    if (word >> 28 == 15) {
        const bool preload = (word & 0x0D30F000) == 0x0510F000 || (word & 0x0D70F000) == 0x0450F000;
        return preload && !(Bit(word, 25) && Bit(word, 4)) ? Class::Nop : Class::Slow;
    }
    const Class cls = ClassifyCommon(word);
    return cls == Class::Slow && IsRegisterOnly(word) ? Class::Helper : cls;
}

constexpr std::uint32_t kAlways = 14U << 28;
constexpr std::uint32_t kUndefined = 0xE7F000F0;  // UDF
constexpr std::uint32_t kNop = 0xE320F000;
constexpr std::uint32_t kS = 1U << 20;
constexpr std::uint32_t kLoad = 1U << 20;
constexpr std::uint32_t kWriteback = 1U << 21;
constexpr std::uint32_t kByte = 1U << 22;
constexpr std::uint32_t kUp = 1U << 23;
constexpr std::uint32_t kPre = 1U << 24;
constexpr std::uint32_t kLink = 1U << 24;

constexpr std::uint32_t SignExtend(std::uint32_t value, unsigned bits) {
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(value << (32 - bits)) >> (32 - bits));
}

enum Opcode : std::uint32_t { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN };

// The monitor uses one set of register fields for both instruction sets. In A32 the register
// pair is implicit, while Thumb allows independent registers and a scaled immediate for words.
void Exclusive(Decoded& d, unsigned cond, unsigned rn, unsigned rt, unsigned rt2, unsigned status, unsigned kind,
               bool load, unsigned offset) {
    const auto bad = [&](unsigned r) { return r == 15 || (d.Thumb() && r == 13); };
    if (rn == 15 || bad(rt) || (kind == 1 && (bad(rt2) || (load && rt == rt2)))) return;
    if (!load && (bad(status) || status == rt || status == rn || (kind == 1 && status == rt2))) return;
    d.cls = Class::Exclusive;
    d.imm = offset;
    d.word = cond | 0x01800090 | kind << 21 | unsigned(load) << 20 | rn << 16 | (load ? rt : status) << 12 | rt2 << 8 |
             (load ? 15 : rt);
}

bool Coprocessor(Decoded& d, std::uint32_t word) {
    if ((word & 0x0FFF0FFF) == 0x0E1D0F70 && Bits(word, 15, 12) != 15) {
        d.cls = Class::ThreadPointer;
        d.word = word;
        return true;
    }
    unsigned op;
    switch (word & 0x0FFF0FFF) {
    case 0x0E070F9A: op = 4; break;
    case 0x0E070FBA: op = 5; break;
    case 0x0E070F95: op = 6; break;
    default: return false;
    }
    d.cls = Class::Barrier;
    d.word = (word & 0xF0000000) | 0x057FF00F | op << 4;
    return true;
}

Decoded DecodeArm(std::uint32_t pc, std::uint32_t word) {
    Decoded d{.pc = pc, .next = pc + 4, .word = word, .pc_operand = pc + 8};
    if ((word >> 25) == 0x79 || (word & 0xFF100000) == 0xF4000000) {
        d.cls = Bit(word, 26) ? Class::NeonMemory : Class::NeonData;
        d.word &= ~0x10000000U;
        return d;
    }
    if (word == 0xF57FF01F || (word >> 4 >= 0xF57FF04 && word >> 4 <= 0xF57FF06)) {
        d.cls = Class::Barrier;
        d.word &= ~0x10000000U;
        return d;
    }
    if ((word >> 28) != 15) {
        if ((word & 0x0F800FF0) == 0x01800F90) {
            const bool load = Bit(word, 20);
            const unsigned rt = load ? Bits(word, 15, 12) : word & 15;
            const unsigned kind = Bits(word, 22, 21);
            d.word = (kUndefined & 0x0FFFFFFF) | (word & 0xF0000000);
            if ((!load || (word & 15) == 15) && (kind != 1 || !(rt & 1)))
                Exclusive(d, word & 0xF0000000, Bits(word, 19, 16), rt, rt + 1, Bits(word, 15, 12), kind, load, 0);
            return d;
        }
        if (Bits(word, 27, 24) == 14 && Coprocessor(d, word)) return d;
    }
    const std::uint32_t branch = pc + 8 + (SignExtend(word, 24) << 2);
    if (word >> 25 == 0x7D) {  // BLX <label>
        d.word = kAlways | 0x0A000000 | kLink;
        d.imm = (branch + (Bit(word, 24) ? 2 : 0)) | 1;
        d.cls = Class::Branch;
        return d;
    }
    switch (Bits(word, 27, 25)) {
    case 0:
        if (!Bit(word, 4) || !Bit(word, 7) || Bits(word, 6, 5) == 0) break;
        d.imm = (Bits(word, 11, 8) << 4) | Bits(word, 3, 0);
        d.word = word & ~(Bit(word, 22) ? 0xF0FU : 0xF00U);
        if (!Bit(word, 20) && Bits(word, 6, 5) != 1) {  // LDRD, STRD
            const unsigned rt = Bits(word, 15, 12);
            if ((rt & 1) != 0 || rt == 14) {
                d.word = kUndefined;
                break;
            }
            d.word |= (rt + 1) << 8;
        }
        break;
    case 1: d.imm = std::rotr(Bits(word, 7, 0), static_cast<int>(Bits(word, 11, 8) * 2)); break;
    case 2: d.imm = Bits(word, 11, 0); break;
    case 5: d.imm = branch; break;
    default: d.imm = Bits(word, 7, 0) * 4; break;  // VFP transfers
    }
    return d;
}

// Encodings whose result the architecture leaves open are refused, except for uses of sp that behave like any register.
class ThumbDecoder {
public:
    ThumbDecoder(std::uint32_t pc, std::uint32_t it) : in_it_((it & 15) != 0) {
        d_.pc = pc;
        d_.pc_operand = pc + 3;
        d_.word = kUndefined;
        d_.it = static_cast<std::uint8_t>((it & 7) == 0 ? 0 : (it & 0xE0) | (it << 1 & 0x1F));
        if (in_it_) condition_ = (it >> 4) << 28;
    }

    Decoded Decode(std::uint32_t raw) {
        d_.next = d_.pc + (raw >> 16 != 0 ? 4 : 2);
        if (raw >> 16 == 0) {
            Narrow(raw);
        } else {
            Wide(raw >> 16, raw & 0xFFFF);
        }
        return d_;
    }

private:
    void Set(std::uint32_t word) { d_.word = condition_ | word; }

    void Set(std::uint32_t word, Class cls) {
        Set(word);
        d_.cls = cls;
    }

    void Data(std::uint32_t opcode, bool s, unsigned rd, unsigned rn, std::uint32_t operand) {
        Set((opcode << 21) | (s ? kS : 0) | (rn << 16) | (rd << 12) | operand);
    }

    void DataImmediate(std::uint32_t opcode, bool s, unsigned rd, unsigned rn, std::uint32_t value,
                       bool sets_carry = false) {
        Data(opcode, s, rd, rn, (1U << 25) | (sets_carry ? 0xF00 : 0));
        d_.imm = value;
    }

    void AlignPc() { d_.pc_operand &= ~3U; }

    // kind: STRH, LDRH 1, LDRSB 2, LDRSH 3 as in A32.
    void TransferImmediate(std::uint32_t mode, std::uint32_t size, bool is_signed, bool load, unsigned rt, unsigned rn,
                           std::uint32_t offset) {
        const std::uint32_t common = mode | (load ? kLoad : 0) | (rn << 16) | (rt << 12);
        d_.imm = offset;
        if (size == 2) {
            Set(0x04000000 | common);
        } else if (size == 0 && !is_signed) {
            Set(0x04000000 | kByte | common);
        } else {
            Set(0x00400090 | common | (size == 0 ? 2U : is_signed ? 3U : 1U) << 5);
        }
    }

    void TransferRegister(std::uint32_t size, bool is_signed, bool load, unsigned rt, unsigned rn, unsigned rm,
                          unsigned shift) {
        const std::uint32_t common = kPre | kUp | (load ? kLoad : 0) | (rn << 16) | (rt << 12) | rm;
        if (size == 2) {
            Set(0x06000000 | common | shift << 7);
        } else if (size == 0 && !is_signed) {
            Set(0x06000000 | kByte | common | shift << 7);
        } else {
            Set(0x00000090 | common | shift << 8 | (size == 0 ? 2U : is_signed ? 3U : 1U) << 5);
        }
    }

    void Jump(std::uint32_t target, std::uint32_t condition, bool link = false) {
        condition_ = condition;
        Set(0x0A000000 | (link ? kLink : 0), Class::Branch);
        d_.imm = target;
    }

    void Narrow(std::uint32_t h) {
        const unsigned low = Bits(h, 2, 0);
        const unsigned middle = Bits(h, 5, 3);
        const unsigned high = Bits(h, 10, 8);
        const std::uint32_t imm5 = Bits(h, 10, 6);
        const std::uint32_t imm8 = Bits(h, 7, 0);
        const bool s = !in_it_;
        const bool load = Bit(h, 11);
        switch (h >> 12) {
        case 0:
        case 1:
            if (Bits(h, 12, 11) != 3) {
                Data(MOV, s, low, 0, imm5 << 7 | Bits(h, 12, 11) << 5 | middle);
            } else if (Bit(h, 10)) {
                DataImmediate(Bit(h, 9) ? SUB : ADD, s, low, middle, Bits(h, 8, 6));
            } else {
                Data(Bit(h, 9) ? SUB : ADD, s, low, middle, Bits(h, 8, 6));
            }
            break;
        case 2: load ? DataImmediate(CMP, true, 0, high, imm8) : DataImmediate(MOV, s, high, 0, imm8); break;
        case 3: DataImmediate(load ? SUB : ADD, s, high, high, imm8); break;
        case 4:
            if (load) {
                AlignPc();
                TransferImmediate(kPre | kUp, 2, false, true, high, 15, imm8 * 4);
            } else if (Bit(h, 10)) {
                HighRegister(h);
            } else {
                NarrowData(Bits(h, 9, 6), s, low, middle);
            }
            break;
        case 5: {
            constexpr std::uint8_t kSize[] = {2, 1, 0, 0, 2, 1, 0, 1};
            const std::uint32_t op = Bits(h, 11, 9);
            TransferRegister(kSize[op], op == 3 || op == 7, op >= 3, low, middle, Bits(h, 8, 6), 0);
            break;
        }
        case 6: TransferImmediate(kPre | kUp, 2, false, load, low, middle, imm5 * 4); break;
        case 7: TransferImmediate(kPre | kUp, 0, false, load, low, middle, imm5); break;
        case 8: TransferImmediate(kPre | kUp, 1, false, load, low, middle, imm5 * 2); break;
        case 9: TransferImmediate(kPre | kUp, 2, false, load, high, 13, imm8 * 4); break;
        case 10:
            if (!load) AlignPc();
            DataImmediate(ADD, false, high, load ? 13 : 15, imm8 * 4);
            break;
        case 11: Miscellaneous(h); break;
        case 12:
            if (imm8 == 0) break;
            // A loaded base register is not written back.
            Set(0x08000000 | kUp | (load ? kLoad : 0) | (load && Bit(imm8, high) ? 0 : kWriteback) | high << 16 | imm8);
            break;
        case 13:
            if (Bits(h, 11, 8) == 15) {
                Set(0x0F000000 | imm8);
            } else if (Bits(h, 11, 8) != 14 && !in_it_) {
                Jump(d_.pc + 4 + (SignExtend(h, 8) << 1), Bits(h, 11, 8) << 28);
            }
            break;
        default:  // 14; 32-bit instructions never get here
            Jump(d_.pc + 4 + (SignExtend(h, 11) << 1), condition_);
            break;
        }
    }

    void NarrowData(std::uint32_t op, bool s, unsigned rd, unsigned rm) {
        switch (op) {
        case 2:
        case 3:
        case 4: Data(MOV, s, rd, 0, rm << 8 | (op - 2) << 5 | 0x10 | rd); break;
        case 5: Data(ADC, s, rd, rd, rm); break;
        case 6: Data(SBC, s, rd, rd, rm); break;
        case 7: Data(MOV, s, rd, 0, rm << 8 | 3 << 5 | 0x10 | rd); break;
        case 8: Data(TST, true, 0, rd, rm); break;
        case 9: DataImmediate(RSB, s, rd, rm, 0); break;
        case 10: Data(CMP, true, 0, rd, rm); break;
        case 11: Data(CMN, true, 0, rd, rm); break;
        case 13: Set((s ? kS : 0) | rd << 16 | rd << 8 | 0x90 | rm); break;  // MUL
        case 15: Data(MVN, s, rd, 0, rm); break;
        default: Data(op == 0 ? AND : op == 1 ? EOR : op == 12 ? ORR : BIC, s, rd, rd, rm); break;
        }
    }

    void HighRegister(std::uint32_t h) {
        const unsigned rd = Bits(h, 2, 0) | Bits(h, 7, 7) << 3;
        const unsigned rm = Bits(h, 6, 3);
        switch (Bits(h, 9, 8)) {
        case 0:
            if (rd != 15 || rm != 15) Data(ADD, false, rd, rd, rm);
            break;
        case 1:
            if (rd != 15 && rm != 15) Data(CMP, true, 0, rd, rm);
            break;
        case 2: Data(MOV, false, rd, 0, rm); break;
        default:
            if (Bits(h, 2, 0) != 0) break;
            if (!Bit(h, 7) && rm == 15) {  // BX pc: to A32 code behind
                Jump(d_.pc_operand & ~3U, condition_);
            } else if (rm != 15) {
                Set((Bit(h, 7) ? 0x012FFF30U : 0x012FFF10U) | rm);
            }
            break;
        }
    }

    void Miscellaneous(std::uint32_t h) {
        const unsigned low = Bits(h, 2, 0);
        const unsigned rm = Bits(h, 5, 3);
        switch (Bits(h, 11, 8)) {
        case 0: DataImmediate(Bit(h, 7) ? SUB : ADD, false, 13, 13, Bits(h, 6, 0) * 4); break;
        case 1:
        case 3:
        case 9:
        case 11:  // CBZ, CBNZ
            if (in_it_) break;
            Set((Bit(h, 11) ? kS : 0) | low << 16, Class::CompareBranch);
            d_.imm = d_.pc + 4 + (Bits(h, 9, 9) << 6 | Bits(h, 7, 3) << 1);
            break;
        case 2: {
            constexpr std::uint32_t kExtend[] = {0x06BF0070, 0x06AF0070, 0x06FF0070, 0x06EF0070};
            Set(kExtend[Bits(h, 7, 6)] | low << 12 | rm);
            break;
        }
        case 4:
        case 5: {  // PUSH
            const std::uint32_t list = Bits(h, 7, 0) | Bits(h, 8, 8) << 14;
            if (list != 0) Set(0x092D0000 | list);
            break;
        }
        case 12:
        case 13: {  // POP
            const std::uint32_t list = Bits(h, 7, 0) | Bits(h, 8, 8) << 15;
            if (list != 0) Set(0x08BD0000 | list);
            break;
        }
        case 6:
            if (h == 0xB650) d_.word = 0xF1010000;  // SETEND LE
            break;
        case 10: {
            constexpr std::uint32_t kReverse[] = {0x06BF0F30, 0x06BF0FB0, 0, 0x06FF0FB0};
            if (Bits(h, 7, 6) != 2) Set(kReverse[Bits(h, 7, 6)] | low << 12 | rm);
            break;
        }
        case 14: d_.word = 0xE1200070 | Bits(h, 7, 4) << 8 | Bits(h, 3, 0); break;  // BKPT ignores the condition
        case 15:
            if (Bits(h, 3, 0) == 0) {
                d_.word = kNop;
            } else if (!in_it_ && Bits(h, 7, 4) != 15 && (Bits(h, 7, 4) != 14 || std::has_single_bit(Bits(h, 3, 0)))) {
                d_.word = kNop;
                d_.it = static_cast<std::uint8_t>(h);
            }
            break;
        default: break;
        }
    }

    void Wide(std::uint32_t h, std::uint32_t k) {
        if ((h & 0xEF00) == 0xEF00) {
            Set(0x02000000 | Bits(h, 12, 12) << 24 | (h & 255) << 16 | k, Class::NeonData);
            return;
        }
        if ((h & 0xFF10) == 0xF900) {
            Set(0x04000000 | (h & 255) << 16 | k, Class::NeonMemory);
            return;
        }
        switch (Bits(h, 12, 9)) {
        case 4: Bit(h, 6) ? DualOrTable(h, k) : Multiple(h, k); break;
        case 5: ShiftedRegister(h, k); break;
        case 6:
        case 7: {
            const std::uint32_t word = (h & 0xFFF) << 16 | k;
            if (Coprocessor(d_, condition_ | word) || !IsVfpEncoding(word)) break;
            // Only A32 can store relative to pc, or load more than one register from there.
            if (!Bit(h, 9) && Bits(h, 3, 0) == 15 && !(Bit(h, 8) && !Bit(h, 5) && Bit(h, 4))) break;
            AlignPc();
            Set(word);
            d_.imm = Bits(k, 7, 0) * 4;
            break;
        }
        case 8:
        case 9:
        case 10:
        case 11:
            if (Bit(k, 15)) {
                BranchOrControl(h, k);
            } else if (Bit(h, 9)) {
                PlainImmediate(h, k);
            } else {
                ModifiedImmediate(h, k);
            }
            break;
        case 12: Single(h, k); break;
        case 13:
            if (!Bit(h, 8)) {
                WideRegister(h, k);
            } else if (Bit(h, 7)) {
                LongMultiply(h, k);
            } else {
                Multiply(h, k);
            }
            break;
        default: break;  // other coprocessors
        }
    }

    void Multiple(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        const bool load = Bit(h, 4);
        const bool writeback = Bit(h, 5);
        const std::uint32_t op = Bits(h, 8, 7);
        if ((op != 1 && op != 2) || rn == 15 || k == 0 || Bit(k, 13)) return;
        if (load ? Bits(k, 15, 14) == 3 : Bit(k, 15)) return;
        if (writeback && Bit(k, rn)) return;
        Set(0x08000000 | (op == 1 ? kUp : kPre) | (writeback ? kWriteback : 0) | (load ? kLoad : 0) | rn << 16 | k);
    }

    void DualOrTable(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        const bool pre = Bit(h, 8);
        const bool writeback = Bit(h, 5);
        const bool load = Bit(h, 4);
        if (!pre && !writeback) {
            if (load && Bit(h, 7) && Bits(k, 15, 5) == 0x780) {
                const unsigned rm = Bits(k, 3, 0);
                if (rn == 13 || rm == 13 || rm == 15) return;
                Set((Bit(k, 4) ? kS : 0) | rn << 16 | rm, Class::TableBranch);
            } else {
                const unsigned rt = k >> 12;
                const unsigned second = Bits(k, 11, 8);
                if (!Bit(h, 7)) {
                    if (!load || second == 15) Exclusive(d_, condition_, rn, rt, 15, second, 0, load, 4 * (k & 255));
                } else if (!load || (k & 15) == 15) {
                    const unsigned op = Bits(k, 7, 4);
                    if (op == 7 || ((op == 4 || op == 5) && second == 15))
                        Exclusive(d_, condition_, rn, rt, second, k & 15, op == 7 ? 1 : op - 2, load, 0);
                }
            }
            return;
        }
        const unsigned rt = Bits(k, 15, 12);
        const unsigned rt2 = Bits(k, 11, 8);
        if (rt == 13 || rt == 15 || rt2 == 13 || rt2 == 15 || (load && rt == rt2)) return;
        if (rn == 15 && (writeback || !load)) return;
        if (writeback && (rn == rt || rn == rt2)) return;
        AlignPc();
        d_.imm = Bits(k, 7, 0) * 4;
        // As in A32: W is set only together with P.
        Set(0x004000D0 | (pre ? kPre : 0) | (Bit(h, 7) ? kUp : 0) | (pre && writeback ? kWriteback : 0) |
                (load ? 0U : 1U) << 5 | rn << 16 | rt << 12 | rt2 << 8,
            rt == rt2 ? Class::Slow : Class::Dual);  // the paired store takes different registers
    }

    // Data processing shared by both T32 operand kinds. `operand` as for DataImmediate and Data.
    void WideData(std::uint32_t op, bool s, unsigned rn, unsigned rd, std::uint32_t operand) {
        constexpr std::uint8_t kNone = 16;
        constexpr std::uint8_t kOpcodes[] = {AND, BIC,   ORR, ORR, EOR,   kNone, kNone, kNone,
                                             ADD, kNone, ADC, SBC, kNone, SUB,   RSB,   kNone};
        std::uint32_t opcode = kOpcodes[op];
        if (opcode == kNone) return;
        if (rd == 15) {
            if (!s || (op != 0 && op != 4 && op != 8 && op != 13)) return;
            opcode = op == 0 ? TST : op == 4 ? TEQ : op == 8 ? CMN : CMP;
            rd = 0;
        }
        if (rn == 15) {
            if (op != 2 && op != 3) return;
            opcode = op == 2 ? MOV : MVN;
            rn = 0;
        } else {
            d_.inverted = op == 3;
        }
        Data(opcode, s, rd, rn, operand);
    }

    void ShiftedRegister(std::uint32_t h, std::uint32_t k) {
        const std::uint32_t op = Bits(h, 8, 5);
        const unsigned rn = Bits(h, 3, 0);
        const unsigned rd = Bits(k, 11, 8);
        const unsigned rm = Bits(k, 3, 0);
        const std::uint32_t shift = (Bits(k, 14, 12) << 2 | Bits(k, 7, 6)) << 7 | Bits(k, 5, 4) << 5 | rm;
        if (rm == 15 || Bit(k, 15)) return;
        if (op == 6) {  // PKHBT, PKHTB
            if (!Bit(h, 4) && !Bit(k, 4) && rn != 15 && rd != 15) Set(0x06800010 | shift | rn << 16 | rd << 12);
            return;
        }
        WideData(op, Bit(h, 4), rn, rd, shift);
    }

    void ModifiedImmediate(std::uint32_t h, std::uint32_t k) {
        const std::uint32_t imm12 = Bits(h, 10, 10) << 11 | Bits(k, 14, 12) << 8 | Bits(k, 7, 0);
        const std::uint32_t byte = imm12 & 0xFF;
        const bool rotated = imm12 >> 10 != 0;
        if (rotated) {
            d_.imm = std::rotr(0x80 | (imm12 & 0x7F), static_cast<int>(imm12 >> 7));
        } else {
            constexpr std::uint32_t kRepeat[] = {1, 0x00010001, 0x01000100, 0x01010101};
            d_.imm = byte * kRepeat[imm12 >> 8];
        }
        WideData(Bits(h, 8, 5), Bit(h, 4), Bits(h, 3, 0), Bits(k, 11, 8), (1U << 25) | (rotated ? 0xF00 : 0));
    }

    void PlainImmediate(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        const unsigned rd = Bits(k, 11, 8);
        const std::uint32_t imm12 = Bits(h, 10, 10) << 11 | Bits(k, 14, 12) << 8 | Bits(k, 7, 0);
        const std::uint32_t shift = Bits(k, 14, 12) << 2 | Bits(k, 7, 6);
        const std::uint32_t low = Bits(k, 4, 0);
        const std::uint32_t op = Bits(h, 8, 4);
        if (rd == 15) return;
        switch (op) {
        case 0x00:
        case 0x0A:
            AlignPc();
            DataImmediate(op == 0 ? ADD : SUB, false, rd, rn, imm12);
            return;
        case 0x04:
        case 0x0C: Set((op == 4 ? 0x03000000 : 0x03400000) | rn << 16 | rd << 12 | imm12); return;
        default: break;
        }
        if (Bit(h, 10) || Bit(k, 5)) return;
        const std::uint32_t registers = rd << 12 | rn;
        if (op == 0x16) {  // BFI, BFC
            Set(0x07C00010 | low << 16 | shift << 7 | registers);
            return;
        }
        if (rn == 15) return;
        switch (op) {
        case 0x10:
        case 0x18: Set(0x06A00010 | (op & 8) << 19 | low << 16 | shift << 7 | registers); break;
        case 0x12:
        case 0x1A:
            if (shift != 0) {
                Set(0x06A00050 | (op & 8) << 19 | low << 16 | shift << 7 | registers);
            } else if (low < 16) {
                Set(0x06A00F30 | (op & 8) << 19 | low << 16 | registers);
            }
            break;
        case 0x14:
        case 0x1C: Set(0x07A00050 | (op & 8) << 19 | low << 16 | shift << 7 | registers); break;
        default: break;
        }
    }

    void BranchOrControl(std::uint32_t h, std::uint32_t k) {
        const std::uint32_t sign = Bits(h, 10, 10);
        const std::uint32_t j1 = Bits(k, 13, 13);
        const std::uint32_t j2 = Bits(k, 11, 11);
        if (!Bit(k, 12) && !Bit(k, 14)) {
            if (Bits(h, 9, 7) == 7) {
                Control(h, k);
            } else if (!in_it_) {
                const std::uint32_t offset =
                    sign << 20 | j2 << 19 | j1 << 18 | Bits(h, 5, 0) << 12 | Bits(k, 10, 0) << 1;
                Jump(d_.pc + 4 + SignExtend(offset, 21), Bits(h, 9, 6) << 28);
            }
            return;
        }
        const std::uint32_t offset = SignExtend(
            sign << 24 | (j1 ^ sign ^ 1) << 23 | (j2 ^ sign ^ 1) << 22 | Bits(h, 9, 0) << 12 | Bits(k, 10, 0) << 1, 25);
        if (Bit(k, 12)) {
            Jump(d_.pc + 4 + offset, condition_, Bit(k, 14));
        } else if (!Bit(k, 0)) {  // BLX
            Jump((d_.pc_operand & ~3U) + offset, condition_, true);
        }
    }

    void Control(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        switch (Bits(h, 10, 4)) {
        case 0x38:  // MSR
            if (rn != 15 && (k & 0x30FF) == 0) Set(0x0120F000 | Bits(k, 11, 8) << 16 | rn);
            break;
        case 0x3A:
            if (Bits(k, 10, 8) == 0) d_.word = kNop;
            break;
        case 0x3B:
            if (h == 0xF3BF && (k == 0x8F2F || (k >= 0x8F40 && k <= 0x8F6F)))
                Set(k == 0x8F2F ? 0x057FF01F : 0x057FF000 | Bits(k, 7, 0), Class::Barrier);
            break;
        case 0x3C:  // BXJ
            if (rn != 15) Set(0x012FFF20 | rn);
            break;
        case 0x3E:  // MRS
            if (Bits(k, 11, 8) != 15 && Bits(k, 7, 0) == 0) Set(0x010F0000 | Bits(k, 11, 8) << 12);
            break;
        default: break;
        }
    }

    void Single(std::uint32_t h, std::uint32_t k) {
        const bool is_signed = Bit(h, 8);
        const std::uint32_t size = Bits(h, 6, 5);
        const bool load = Bit(h, 4);
        const unsigned rn = Bits(h, 3, 0);
        const unsigned rt = Bits(k, 15, 12);
        if (size == 3 || (is_signed && (!load || size == 2)) || (rn == 15 && !load)) return;
        if (rt == 15 && !(load && size == 2)) {  // preload and unallocated hints
            const bool offset = rn == 15 || Bit(h, 7) || Bits(k, 11, 6) == 0 || Bits(k, 11, 8) == 12;
            if (load && offset) d_.word = kNop;
            return;
        }
        if (rn == 15) {
            AlignPc();
            TransferImmediate(kPre | (Bit(h, 7) ? kUp : 0), size, is_signed, true, rt, rn, Bits(k, 11, 0));
        } else if (Bit(h, 7)) {
            TransferImmediate(kPre | kUp, size, is_signed, load, rt, rn, Bits(k, 11, 0));
        } else if (Bit(k, 11)) {
            const bool pre = Bit(k, 10);
            const bool up = Bit(k, 9);
            const bool writeback = Bit(k, 8);
            if ((!pre && !writeback) || (writeback && rn == rt)) return;
            // P = U = 1 without writeback is an unprivileged access, the same thing in user mode.
            TransferImmediate((pre ? kPre : 0) | (up ? kUp : 0) | (pre && writeback ? kWriteback : 0), size, is_signed,
                              load, rt, rn, Bits(k, 7, 0));
        } else if (Bits(k, 10, 6) == 0 && Bits(k, 3, 0) != 15) {
            TransferRegister(size, is_signed, load, rt, rn, Bits(k, 3, 0), Bits(k, 5, 4));
        }
    }

    void WideRegister(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        const unsigned rd = Bits(k, 11, 8);
        const unsigned rm = Bits(k, 3, 0);
        const std::uint32_t op = Bits(h, 6, 4);
        const std::uint32_t op2 = Bits(k, 6, 4);
        const std::uint32_t registers = rn << 16 | rd << 12 | rm;
        if (Bits(k, 15, 12) != 15 || rd == 15 || rm == 15) return;
        if (!Bit(h, 7)) {
            if (Bits(k, 7, 4) == 0 && rn != 15) {  // shift by register
                Data(MOV, Bit(h, 4), rd, 0, rm << 8 | Bits(h, 6, 5) << 5 | 0x10 | rn);
            } else if (Bit(k, 7) && !Bit(k, 6) && op < 6) {
                constexpr std::uint32_t kExtend[] = {0x06B, 0x06F, 0x068, 0x06C, 0x06A, 0x06E};
                Set(kExtend[op] << 20 | 0x70 | Bits(k, 5, 4) << 10 | registers);
            }
            return;
        }
        if (rn == 15) return;
        if (!Bit(k, 7)) {  // parallel addition and subtraction
            constexpr std::uint32_t kShapes[] = {4, 0, 1, 8, 7, 3, 2, 8};
            if ((op2 & 3) == 3 || kShapes[op] == 8) return;
            Set(0x06000F10 | (op2 + 1) << 20 | kShapes[op] << 5 | registers);
            return;
        }
        if (Bit(k, 6)) return;
        const std::uint32_t variant = Bits(k, 5, 4);
        switch (op) {
        case 0: {  // QADD, QDADD, QSUB, QDSUB
            const std::uint32_t swapped = (variant & 1) << 1 | variant >> 1;
            Set(0x01000050 | swapped << 21 | registers);
            break;
        }
        case 1: {
            constexpr std::uint32_t kReverse[] = {0x06BF0F30, 0x06BF0FB0, 0x06FF0F30, 0x06FF0FB0};
            if (rn == rm) Set(kReverse[variant] | rd << 12 | rm);
            break;
        }
        case 2:
            if (variant == 0) Set(0x06800FB0 | registers);  // SEL
            break;
        case 3:
            if (variant == 0 && rn == rm) Set(0x016F0F10 | rd << 12 | rm);  // CLZ
            break;
        default: break;
        }
    }

    void Multiply(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        const unsigned ra = Bits(k, 15, 12);
        const unsigned rd = Bits(k, 11, 8);
        const unsigned rm = Bits(k, 3, 0);
        const std::uint32_t low = Bits(k, 4, 4);
        const bool second = Bit(k, 5);
        const std::uint32_t registers = rd << 16 | rm << 8 | rn;
        const std::uint32_t accumulate = registers | ra << 12;
        const bool plain = ra == 15;
        if (rn == 15 || rd == 15 || rm == 15 || Bits(k, 7, 6) != 0) return;
        const std::uint32_t op = Bits(h, 6, 4);
        if (second && op != 1) return;
        switch (op) {
        case 0:
            if (low == 0) {
                Set(plain ? 0x00000090 | registers : 0x00200090 | accumulate);
            } else if (!plain) {
                Set(0x00600090 | accumulate);
            }
            break;
        case 1:
            Set((plain ? 0x01600080 | registers : 0x01000080 | accumulate) | low << 6 | (second ? 1U : 0U) << 5);
            break;
        case 2: Set(0x07000010 | low << 5 | accumulate); break;
        case 3: Set((plain ? 0x012000A0 | registers : 0x01200080 | accumulate) | low << 6); break;
        case 4: Set(0x07000050 | low << 5 | accumulate); break;
        case 5: Set(0x07500010 | low << 5 | accumulate); break;
        case 6:
            if (!plain) Set(0x075000D0 | low << 5 | accumulate);
            break;
        default:
            if (low == 0) Set(0x07800010 | accumulate);
            break;
        }
    }

    void LongMultiply(std::uint32_t h, std::uint32_t k) {
        const unsigned rn = Bits(h, 3, 0);
        const unsigned low = Bits(k, 15, 12);
        const unsigned high = Bits(k, 11, 8);
        const unsigned rm = Bits(k, 3, 0);
        const std::uint32_t registers = high << 16 | low << 12 | rm << 8 | rn;
        const std::uint32_t op2 = Bits(k, 7, 4);
        // SDIV/UDIV occupy the long multiply space with Ra fixed to 1111.
        if ((h & 0xffd0U) == 0xfb90U && low == 15 && op2 == 15) {
            if (rn != 15 && rm != 15 && high != 15) Set((Bit(h, 5) ? 0x07300010U : 0x07100010U) | registers);
            return;
        }
        if (rn == 15 || low == 15 || high == 15 || rm == 15 || low == high) return;
        switch (Bits(h, 6, 4) << 4 | op2) {
        case 0x00: Set(0x00C00090 | registers); break;  // SMULL
        case 0x20: Set(0x00800090 | registers); break;  // UMULL
        case 0x40: Set(0x00E00090 | registers); break;  // SMLAL
        case 0x60: Set(0x00A00090 | registers); break;  // UMLAL
        case 0x66: Set(0x00400090 | registers); break;  // UMAAL
        case 0x48:
        case 0x49:
        case 0x4A:
        case 0x4B: Set(0x01400080 | (op2 & 1) << 6 | (op2 & 2) << 4 | registers); break;  // SMLALxy
        case 0x4C:
        case 0x4D: Set(0x07400010 | (op2 & 1) << 5 | registers); break;  // SMLALD
        case 0x5C:
        case 0x5D: Set(0x07400050 | (op2 & 1) << 5 | registers); break;  // SMLSLD
        default: break;
        }
    }

    Decoded d_;
    bool in_it_;
    std::uint32_t condition_ = kAlways;
};

}  // namespace

Class Classify(const Decoded& instruction) {
    if (instruction.cls != Class::Unknown) return instruction.cls;
    const Class cls = ClassifyWord(instruction.word);
    // The kernel's helper only gets the word.
    return instruction.inverted && cls == Class::Helper ? Class::Slow : cls;
}

Decoded Decode(std::uint32_t pc, std::uint32_t raw, std::uint32_t it) {
    if ((pc & 1) == 0) return DecodeArm(pc, raw);
    // ThumbDecoder rejects IT blocks with condition 15, so `it` never asks for one.
    return ThumbDecoder(pc, it).Decode(raw);
}

std::uint32_t FormOf(std::uint32_t word, Class cls) {
    switch (cls) {
    case Class::DataProcessing: {
        const DataFields f(word);
        if (f.immediate) return word & ~0xFFFU;
        return f.register_shift || f.PlainRegister() ? word : (word & ~0xF80U) | 0x80;
    }
    case Class::MoveWide: return word & ~0xF0FFFU;
    case Class::Single: return Bit(word, 25) ? word : word & ~0xFFFU;
    case Class::Branch: return word & ~0xFFFFFFU;
    // The registers of the VFP are operands of generic handlers.
    case Class::VfpSingle: return word & ~0x0040F0FFU;
    case Class::VfpCompare: return word & ~0x0040F02FU;
    case Class::VfpData: return word & ~((word & 0x00B00000) == 0x00B00000 ? 0x0040F02FU : 0x004FF0AFU);
    default: return word;
    }
}

std::uint16_t MayWrite(std::uint32_t word, Class cls) {
    const auto bit = [word](unsigned low) {
        return static_cast<std::uint16_t>(1U << Bits(word, low + 3, low) & 0x7FFF);
    };
    constexpr std::uint16_t kAll = 0x7FFF;
    constexpr std::uint16_t kLr = 1U << 14;
    switch (cls) {
    case Class::Exclusive: return static_cast<std::uint16_t>(bit(12) | (Bits(word, 22, 20) == 3 ? bit(8) : 0));
    case Class::ThreadPointer: return bit(12);
    case Class::NeonMemory: return (word & 15) == 15 ? 0 : bit(16);
    case Class::Nop:
    case Class::CompareBranch:
    case Class::VfpData:
    case Class::VfpCompare:
    case Class::VfpFlags:
    case Class::NeonData:
    case Class::Barrier:
    case Class::VfpSingle:
    case Class::TableBranch: return 0;
    case Class::VfpMove:
    case Class::VfpControl: return Bit(word, 20) ? bit(12) : std::uint16_t{0};
    case Class::VfpMovePair: return static_cast<std::uint16_t>(Bit(word, 20) ? bit(12) | bit(16) : 0);
    case Class::VfpMultiple: return Bit(word, 21) ? bit(16) : std::uint16_t{0};
    case Class::Slow:
    case Class::Helper: return kAll;
    case Class::DataProcessing: return DataFields(word).Compare() ? std::uint16_t{0} : bit(12);
    case Class::MoveWide:
    case Class::Extend:
    case Class::Unary:
    case Class::Saturate:
    case Class::Pack:
    case Class::ExtractField:
    case Class::InsertField: return bit(12);
    case Class::Multiple:
        return static_cast<std::uint16_t>((Bit(word, 20) ? word & kAll : 0) | (Bit(word, 21) ? bit(16) : 0));
    case Class::Branch: return Bit(word, 24) ? kLr : std::uint16_t{0};
    case Class::BranchRegister: return Bits(word, 7, 4) == 3 ? kLr : std::uint16_t{0};
    case Class::Dual: return static_cast<std::uint16_t>(bit(8) | bit(12) | bit(16));
    default: return static_cast<std::uint16_t>(bit(12) | bit(16));
    }
}

RegisterUse DataUse(std::uint32_t word) {
    const DataFields f(word);
    RegisterUse use;
    if (f.UsesRn()) use.reads |= 1U << f.rn;
    if (!f.immediate) use.reads |= 1U << f.rm;
    if (f.register_shift) use.reads |= 1U << Bits(word, 11, 8);
    if (!f.Compare()) use.writes |= 1U << f.rd;
    use.pure = !f.s && !f.UsesCarry() && !f.Rrx() && f.rd != 15;
    return use;
}

RegisterUse UseOf(std::uint32_t word, Class cls) {
    const auto bit = [word](unsigned low) { return static_cast<std::uint16_t>(1U << Bits(word, low + 3, low)); };
    if (cls == Class::Nop) return {.pure = true};
    if (word >> 28 != 14) return {};
    switch (cls) {
    case Class::DataProcessing: return DataUse(word);
    case Class::MoveWide: return {true, Bit(word, 22) ? bit(12) : std::uint16_t{0}, bit(12)};
    case Class::Multiply:
        return {!Bit(word, 20), static_cast<std::uint16_t>(bit(0) | bit(8) | (Bits(word, 24, 21) != 0 ? bit(12) : 0)),
                bit(16)};
    case Class::Pack:
    case Class::Extend: return {true, static_cast<std::uint16_t>(bit(0) | bit(16)), bit(12)};
    case Class::Unary:
    case Class::ExtractField: return {true, bit(0), bit(12)};
    case Class::InsertField: return {true, static_cast<std::uint16_t>(bit(0) | bit(12)), bit(12)};
    case Class::VfpData:
    case Class::VfpCompare: return {.pure = true};
    case Class::VfpMove:
    case Class::VfpMovePair: {
        const auto registers = static_cast<std::uint16_t>(bit(12) | (cls == Class::VfpMovePair ? bit(16) : 0));
        return Bit(word, 20) ? RegisterUse{true, 0, registers} : RegisterUse{true, registers, 0};
    }
    default: return {};
    }
}

}  // namespace fastarm
