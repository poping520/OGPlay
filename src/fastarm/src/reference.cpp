#include "reference.h"
#include "neon.h"

#include "direct_memory.h"
#include "hook_scope.h"
#include "vfp.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>

namespace fastarm {
namespace {

constexpr std::uint32_t kN = 1U << 31;
constexpr std::uint32_t kZ = 1U << 30;
constexpr std::uint32_t kC = 1U << 29;
constexpr std::uint32_t kV = 1U << 28;
constexpr std::uint32_t kQ = 1U << 27;
constexpr std::uint32_t kGe = 0xFU << 16;

constexpr std::int32_t Signed(std::uint32_t value) {
    return static_cast<std::int32_t>(value);
}

constexpr std::int32_t Half(std::uint32_t value, bool top) {
    return static_cast<std::int16_t>(top ? value >> 16 : value);
}

struct Shifted {
    std::uint32_t value;
    bool carry;
};

Shifted ShiftImmediate(std::uint32_t value, unsigned type, unsigned amount, bool carry) {
    switch (type) {
    case 0:
        if (amount == 0) return {value, carry};
        return {value << amount, Bit(value, 32 - amount)};
    case 1:
        if (amount == 0) return {0, Bit(value, 31)};
        return {value >> amount, Bit(value, amount - 1)};
    case 2:
        if (amount == 0) return {Bit(value, 31) ? ~0U : 0U, Bit(value, 31)};
        return {static_cast<std::uint32_t>(static_cast<std::int32_t>(value) >> amount), Bit(value, amount - 1)};
    default:
        if (amount == 0) return {(value >> 1) | (carry ? kN : 0), Bit(value, 0)};
        return {std::rotr(value, static_cast<int>(amount)), Bit(value, amount - 1)};
    }
}

Shifted ShiftRegister(std::uint32_t value, unsigned type, unsigned amount, bool carry) {
    if (amount == 0) return {value, carry};
    switch (type) {
    case 0:
        if (amount < 32) return {value << amount, Bit(value, 32 - amount)};
        return {0, amount == 32 && Bit(value, 0)};
    case 1:
        if (amount < 32) return {value >> amount, Bit(value, amount - 1)};
        return {0, amount == 32 && Bit(value, 31)};
    case 2:
        if (amount < 32) {
            return {static_cast<std::uint32_t>(static_cast<std::int32_t>(value) >> amount), Bit(value, amount - 1)};
        }
        return {Bit(value, 31) ? ~0U : 0U, Bit(value, 31)};
    default: {
        const std::uint32_t result = std::rotr(value, static_cast<int>(amount & 31));
        return {result, Bit(result, 31)};
    }
    }
}

// Works on a copy of the registers and commits only on success, so every fault is precise.
class Stepper {
public:
    Stepper(Context& context, Host* host, const Decoded& instruction)
        : context_(context), host_(host), d_(instruction), insn_(instruction.word), nzcv_(context.nzcv) {
        std::memcpy(regs_, context.regs, sizeof(regs_));
        regs_[15] = d_.pc_operand;
        result_.next_pc = d_.next;
    }

    StepResult Run() {
        const std::uint32_t condition = insn_ >> 28;
        if (condition == 15) return Unconditional() ? Commit() : Unsupported();
        if (!ConditionPassed(condition, nzcv_)) return Commit();
        if (d_.cls == Class::ThreadPointer) {
            regs_[Bits(insn_, 15, 12)] = context_.state.thread_pointer;
            return Commit();
        }
        if (d_.cls == Class::Barrier) {
            if (Bits(insn_, 7, 4) == 1)
                context_.exclusive.size = 0;
            else
                std::atomic_thread_fence(std::memory_order_seq_cst);
            return Commit();
        }
        if (d_.cls == Class::Exclusive) {
            switch (Bits(insn_, 22, 21)) {
            case 0: Exclusive<std::uint32_t>(); break;
            case 1: Exclusive<std::uint64_t>(); break;
            case 2: Exclusive<std::uint8_t>(); break;
            case 3: Exclusive<std::uint16_t>(); break;
            }
            return result_.status == StepStatus::Ok ? Commit() : result_;
        }
        if (d_.cls == Class::NeonData) return ExecuteNeon(context_, insn_) ? Commit() : Unsupported();
        if (d_.cls == Class::NeonMemory) {
            if (!TransferNeon()) return Unsupported();
            return result_.status == StepStatus::Ok ? Commit() : result_;
        }
        if (d_.cls == Class::CompareBranch) {
            if ((regs_[Bits(insn_, 19, 16)] != 0) == Bit(insn_, 20)) Jump(d_.imm);
            return Commit();
        }
        if (d_.cls == Class::TableBranch) {
            const unsigned shift = Bit(insn_, 20) ? 1 : 0;
            std::uint32_t value = 0;
            if (!Read(regs_[Bits(insn_, 19, 16)] + (regs_[Bits(insn_, 3, 0)] << shift), 1U << shift, value)) {
                return result_;
            }
            Jump((d_.pc_operand + 2 * value) | 1);
            return Commit();
        }
        bool known = false;
        switch (Bits(insn_, 27, 25)) {
        case 0: known = Group0(); break;
        case 1: known = Group1(); break;
        case 2: known = LoadStoreWord(false); break;
        case 3: known = Bit(insn_, 4) ? Media() : LoadStoreWord(true); break;
        case 4: known = LoadStoreMultiple(); break;
        case 5: known = Branch(); break;
        case 6: known = Vfp(); break;
        case 7:
            if (!Bit(insn_, 24)) {
                known = Vfp();
                break;
            }
            result_.svc_immediate = Bits(insn_, 23, 0);
            result_.status = StepStatus::Supervisor;
            context_.nzcv = WithIt(nzcv_, d_.it);
            return result_;
        default: break;
        }
        if (!known) return Unsupported();
        if (result_.status != StepStatus::Ok) return result_;
        return Commit();
    }

private:
    StepResult Commit() {
        std::memcpy(context_.regs, regs_, sizeof(std::uint32_t) * 15);
        context_.nzcv = WithIt(nzcv_, d_.it);
        return result_;
    }

    StepResult Unsupported() {
        result_.status = StepStatus::Unsupported;
        result_.next_pc = d_.pc;
        return result_;
    }

    bool Unconditional() {
        if ((insn_ & 0x0D30F000) == 0x0510F000 || (insn_ & 0x0D70F000) == 0x0450F000) {  // PLD, PLDW, PLI
            return !Bit(insn_, 25) || !Bit(insn_, 4);
        }
        return insn_ == 0xF1010000;  // SETEND LE
    }

    void Jump(std::uint32_t target) {
        result_.next_pc = target;
        result_.wrote_pc = true;
    }

    void WriteRegister(unsigned index, std::uint32_t value) {
        if (index == 15) {
            Jump(value);
        } else {
            regs_[index] = value;
        }
    }

    void SetNz(std::uint32_t value) { nzcv_ = (nzcv_ & ~(kN | kZ)) | (value & kN) | (value == 0 ? kZ : 0); }

    void SetCarry(bool carry) { nzcv_ = (nzcv_ & ~kC) | (carry ? kC : 0); }

    std::uint32_t AddWithCarry(std::uint32_t a, std::uint32_t b, bool carry, bool set_flags) {
        const std::uint64_t wide = std::uint64_t{a} + b + (carry ? 1 : 0);
        const auto value = static_cast<std::uint32_t>(wide);
        if (set_flags) {
            SetNz(value);
            SetCarry((wide >> 32) != 0);
            nzcv_ = (nzcv_ & ~kV) | (((a ^ value) & (b ^ value) & kN) != 0 ? kV : 0);
        }
        return value;
    }

    bool Read(std::uint32_t address, std::uint32_t size, std::uint32_t& value) {
        const auto page = context_.read_table[address >> AddressSpace::kPageBits];
        if (page && (address & (size - 1)) == 0) {
            const auto host = page + address;
            value = size == 4   ? LoadAligned<std::uint32_t>(host)
                    : size == 2 ? LoadAligned<std::uint16_t>(host)
                                : LoadAligned<std::uint8_t>(host);
            return true;
        }
        std::uint8_t bytes[4] = {};
        std::uint32_t i = 0;
        for (; i < size; ++i) {
            const std::uint32_t at = address + i;
            const std::uintptr_t bias = context_.read_table[at >> AddressSpace::kPageBits];
            if (bias == 0) break;
            bytes[i] = LoadAligned<std::uint8_t>(bias + at);
        }
        if (i == size) {
            std::memcpy(&value, bytes, sizeof(value));
            return true;
        }
        if (host_ != nullptr && ReadHook(address, size, value)) return true;
        return Fault(address + i, AccessType::Read);
    }

    bool Write(std::uint32_t address, std::uint32_t size, std::uint32_t value) {
        const auto page = context_.write_table[address >> AddressSpace::kPageBits];
        if (page && (address & (size - 1)) == 0) {
            const auto host = page + address;
            if (size == 4)
                StoreAligned<std::uint32_t>(host, value);
            else if (size == 2)
                StoreAligned<std::uint16_t>(host, value);
            else
                StoreAligned<std::uint8_t>(host, value);
            return true;
        }
        std::uintptr_t targets[4];
        std::uint32_t i = 0;
        for (; i < size; ++i) {
            const std::uint32_t at = address + i;
            const std::uintptr_t bias = context_.write_table[at >> AddressSpace::kPageBits];
            if (bias == 0) break;
            targets[i] = bias + at;
        }
        if (i == size) {
            for (i = 0; i < size; ++i)
                StoreAligned<std::uint8_t>(targets[i], value >> (8 * i));
            return true;
        }
        if (host_ != nullptr && WriteHook(address, size, value)) return true;
        return Fault(address + i, AccessType::Write);
    }

    bool ReadHook(std::uint32_t address, std::uint32_t size, std::uint32_t& value) {
        const HookScope scope(context_, HookScope::After::Guest);
        return host_->ReadMemory(GuestAddress{address}, size, value);
    }

    bool WriteHook(std::uint32_t address, std::uint32_t size, std::uint32_t value) {
        const HookScope scope(context_, HookScope::After::Guest);
        return host_->WriteMemory(GuestAddress{address}, size, value);
    }

    // Write mapped units only after every hook has accepted the transfer.
    bool WriteWords(std::uint32_t address, const std::uint32_t* values, unsigned count, unsigned unit = 4) {
        std::uint32_t done = 0;
        for (unsigned pass = 0; pass < 2; pass++) {
            for (unsigned i = 0; i < count; i++) {
                const auto at = address + i * unit;
                if (pass == 0) {
                    if (context_.write_table[at >> 12] && context_.write_table[(at + unit - 1) >> 12]) continue;
                    done |= 1U << i;
                } else if (Bit(done, i))
                    continue;
                std::uint32_t value = 0;
                std::memcpy(&value, reinterpret_cast<const std::uint8_t*>(values) + i * unit, unit);
                if (!Write(at, unit, value)) return false;
            }
        }
        return true;
    }

    bool Fault(std::uint32_t address, AccessType access) {
        result_.status = StepStatus::MemoryFault;
        result_.next_pc = d_.pc;
        result_.fault_address = address;
        result_.fault_access = access;
        return false;
    }

    bool DataProcessing(Shifted operand) {
        const unsigned opcode = Bits(insn_, 24, 21);
        if (d_.inverted) operand.value = ~operand.value;
        const bool s = Bit(insn_, 20);
        const unsigned rd = Bits(insn_, 15, 12);
        const std::uint32_t n = regs_[Bits(insn_, 19, 16)];
        const bool compare = opcode >= 8 && opcode <= 11;
        // "S" with rd == pc is an exception return.
        if (s && rd == 15 && !compare) return false;
        const bool carry = (nzcv_ & kC) != 0;
        const std::uint32_t m = operand.value;
        std::uint32_t value = 0;
        bool logical = false;
        switch (opcode) {
        case 0:
        case 8:
            value = n & m;
            logical = true;
            break;
        case 1:
        case 9:
            value = n ^ m;
            logical = true;
            break;
        case 2:
        case 10: value = AddWithCarry(n, ~m, true, s); break;
        case 3: value = AddWithCarry(~n, m, true, s); break;
        case 4:
        case 11: value = AddWithCarry(n, m, false, s); break;
        case 5: value = AddWithCarry(n, m, carry, s); break;
        case 6: value = AddWithCarry(n, ~m, carry, s); break;
        case 7: value = AddWithCarry(~n, m, carry, s); break;
        case 12:
            value = n | m;
            logical = true;
            break;
        case 13:
            value = m;
            logical = true;
            break;
        case 14:
            value = n & ~m;
            logical = true;
            break;
        default:
            value = ~m;
            logical = true;
            break;
        }
        if (logical && s) {
            SetNz(value);
            SetCarry(operand.carry);
        }
        // Only A32 data processing can change the instruction set.
        if (!compare) WriteRegister(rd, rd == 15 && d_.Thumb() ? value | 1 : value);
        return true;
    }

    bool Group0() {
        const bool bit4 = Bit(insn_, 4);
        const bool bit7 = Bit(insn_, 7);
        if (bit4 && bit7) return Bits(insn_, 6, 5) == 0 ? Multiply() : LoadStoreExtra();
        if (Bits(insn_, 24, 23) == 2 && !Bit(insn_, 20)) return Miscellaneous();
        const bool carry = (nzcv_ & kC) != 0;
        const unsigned type = Bits(insn_, 6, 5);
        const std::uint32_t m = regs_[Bits(insn_, 3, 0)];
        if (!bit4) return DataProcessing(ShiftImmediate(m, type, Bits(insn_, 11, 7), carry));
        if (Bits(insn_, 3, 0) == 15 || Bits(insn_, 11, 8) == 15 || Bits(insn_, 15, 12) == 15 ||
            Bits(insn_, 19, 16) == 15) {
            // Rd/Rn are "should be zero" for MOV and compares respectively; only real register uses are refused.
            const unsigned opcode = Bits(insn_, 24, 21);
            const bool uses_rn = opcode != 13 && opcode != 15;
            const bool uses_rd = opcode < 8 || opcode > 11;
            if (Bits(insn_, 3, 0) == 15 || Bits(insn_, 11, 8) == 15 || (uses_rn && Bits(insn_, 19, 16) == 15) ||
                (uses_rd && Bits(insn_, 15, 12) == 15)) {
                return false;
            }
        }
        return DataProcessing(ShiftRegister(m, type, regs_[Bits(insn_, 11, 8)] & 0xFF, carry));
    }

    // Signed saturation to 32 bits, recording it in Q.
    std::uint32_t Saturate(std::int64_t value) {
        constexpr std::int64_t kMax = std::numeric_limits<std::int32_t>::max();
        constexpr std::int64_t kMin = std::numeric_limits<std::int32_t>::min();
        if (value > kMax || value < kMin) {
            nzcv_ |= kQ;
            value = value > kMax ? kMax : kMin;
        }
        return static_cast<std::uint32_t>(value);
    }

    // Wrapping result of an accumulation that sets Q on signed overflow.
    std::uint32_t Accumulate(std::int64_t value) {
        if (value != static_cast<std::int32_t>(value)) nzcv_ |= kQ;
        return static_cast<std::uint32_t>(value);
    }

    bool Multiply() {
        const bool s = Bit(insn_, 20);
        const unsigned rd = Bits(insn_, 19, 16);
        const unsigned ra = Bits(insn_, 15, 12);
        const std::uint32_t m = regs_[Bits(insn_, 11, 8)];
        const std::uint32_t n = regs_[Bits(insn_, 3, 0)];
        const unsigned op = Bits(insn_, 24, 21);
        if (rd == 15 || Bits(insn_, 11, 8) == 15 || Bits(insn_, 3, 0) == 15) return false;
        if (op <= 3) {
            if ((op >= 2 && s) || (op != 0 && ra == 15)) return false;
            if (op == 2) {  // UMAAL
                if (ra == rd) return false;
                const std::uint64_t sum = std::uint64_t{n} * m + regs_[rd] + regs_[ra];
                regs_[ra] = static_cast<std::uint32_t>(sum);
                regs_[rd] = static_cast<std::uint32_t>(sum >> 32);
                return true;
            }
            std::uint32_t value = n * m;
            if (op == 1) value += regs_[ra];
            if (op == 3) value = regs_[ra] - value;
            regs_[rd] = value;
            if (s) SetNz(value);
            return true;
        }
        if (op > 7 || ra == 15 || ra == rd) return false;
        std::uint64_t value =
            op >= 6
                ? static_cast<std::uint64_t>(std::int64_t{static_cast<std::int32_t>(n)} * static_cast<std::int32_t>(m))
                : std::uint64_t{n} * m;
        if ((op & 1) != 0) value += (std::uint64_t{regs_[rd]} << 32) | regs_[ra];
        regs_[ra] = static_cast<std::uint32_t>(value);
        regs_[rd] = static_cast<std::uint32_t>(value >> 32);
        if (s) nzcv_ = (nzcv_ & ~(kN | kZ)) | (regs_[rd] & kN) | (value == 0 ? kZ : 0);
        return true;
    }

    bool Miscellaneous() {
        const unsigned op = Bits(insn_, 22, 21);
        const unsigned op2 = Bits(insn_, 7, 4);
        const unsigned rm = Bits(insn_, 3, 0);
        const unsigned rd = Bits(insn_, 15, 12);
        if ((op2 & 9) == 8) return HalfwordMultiply();
        if (op2 == 5) {  // QADD, QSUB, QDADD, QDSUB
            const unsigned rn = Bits(insn_, 19, 16);
            if (rd == 15 || rn == 15 || rm == 15) return false;
            std::int64_t n = Signed(regs_[rn]);
            if ((op & 2) != 0) n = Signed(Saturate(n * 2));
            regs_[rd] = Saturate((op & 1) != 0 ? Signed(regs_[rm]) - n : Signed(regs_[rm]) + n);
            return true;
        }
        if (op == 1 && op2 == 7) {  // BKPT
            if (insn_ >> 28 != 14) return false;
            result_.status = StepStatus::Breakpoint;
            result_.next_pc = d_.pc;
            result_.svc_immediate = (Bits(insn_, 19, 8) << 4) | rm;
            return true;
        }
        if (op == 1 && op2 >= 1 && op2 <= 3 && rm != 15) {  // BX, BXJ (no Jazelle: the same), BLX
            Jump(regs_[rm]);
            if (op2 == 3) regs_[14] = d_.next;
            return true;
        }
        if (op == 3 && op2 == 1 && rm != 15 && rd != 15) {  // CLZ
            regs_[rd] = static_cast<std::uint32_t>(std::countl_zero(regs_[rm]));
            return true;
        }
        if (op2 == 0 && op == 0 && rd != 15) {  // MRS Rd, APSR
            regs_[rd] = nzcv_ & 0xF8FF03DF;     // execution state reads as zero
            return true;
        }
        if (op2 == 0 && op == 1 && rd == 15 && rm != 15 && Bits(insn_, 19, 16) != 0) return WriteStatus(regs_[rm]);
        return false;
    }

    // User mode can change NZCVQ, GE and E; big-endian data is not supported.
    bool WriteStatus(std::uint32_t value) {
        std::uint32_t mask = 0;
        if (Bit(insn_, 19)) mask |= kN | kZ | kC | kV | kQ;
        if (Bit(insn_, 18)) mask |= kGe;
        if (Bit(insn_, 17) && Bit(value, 9)) return false;
        nzcv_ = (nzcv_ & ~mask) | (value & mask);
        return true;
    }

    // SMLAxy, SMLAWy, SMULWy, SMLALxy, SMULxy.
    bool HalfwordMultiply() {
        const unsigned op = Bits(insn_, 22, 21);
        const unsigned rd = Bits(insn_, 19, 16);
        const unsigned ra = Bits(insn_, 15, 12);
        const unsigned rm = Bits(insn_, 11, 8);
        const unsigned rn = Bits(insn_, 3, 0);
        const bool x = Bit(insn_, 5);
        if (rd == 15 || rm == 15 || rn == 15) return false;
        const std::int64_t m = Half(regs_[rm], Bit(insn_, 6));
        const std::int64_t product = op == 1 ? (Signed(regs_[rn]) * m) >> 16 : Half(regs_[rn], x) * m;
        if (op == 3 || (op == 1 && x)) {
            regs_[rd] = static_cast<std::uint32_t>(product);
            return true;
        }
        if (ra == 15) return false;
        if (op == 2) {
            if (ra == rd) return false;
            return AccumulateLong(rd, ra, product);
        }
        regs_[rd] = Accumulate(product + Signed(regs_[ra]));
        return true;
    }

    bool AccumulateLong(unsigned high, unsigned low, std::int64_t addend) {
        const std::uint64_t sum =
            ((std::uint64_t{regs_[high]} << 32) | regs_[low]) + static_cast<std::uint64_t>(addend);
        regs_[low] = static_cast<std::uint32_t>(sum);
        regs_[high] = static_cast<std::uint32_t>(sum >> 32);
        return true;
    }

    bool Group1() {
        const unsigned op = Bits(insn_, 24, 20);
        const unsigned rd = Bits(insn_, 15, 12);
        const std::uint32_t imm16 = (Bits(insn_, 19, 16) << 12) | Bits(insn_, 11, 0);
        if (op == 0x10 || op == 0x14) {  // MOVW, MOVT
            if (rd == 15) return false;
            regs_[rd] = op == 0x10 ? imm16 : (regs_[rd] & 0xFFFF) | (imm16 << 16);
            return true;
        }
        const std::uint32_t value = d_.imm;
        if (op == 0x12) {  // NOP-compatible hints, MSR immediate
            if ((insn_ & 0x0FFFFF00) == 0x0320F000) return true;
            return rd == 15 && Bits(insn_, 19, 16) != 0 && WriteStatus(value);
        }
        if (op == 0x16) return false;
        return DataProcessing({value, Bits(insn_, 11, 8) == 0 ? (nzcv_ & kC) != 0 : Bit(value, 31)});
    }

    // Common addressing for single transfers. `transfer` performs the access.
    template <typename Transfer>
    bool Single(std::uint32_t offset, unsigned rt_count, Transfer transfer) {
        const bool p = Bit(insn_, 24);
        const bool u = Bit(insn_, 23);
        const bool w = Bit(insn_, 21);
        const unsigned rn = Bits(insn_, 19, 16);
        const unsigned rt = Bits(insn_, 15, 12);
        if (!p && w && rt_count == 2) return false;
        const bool writeback = !p || w;  // P = 0, W = 1 is an unprivileged access, the same thing in user mode
        if (writeback && (rn == 15 || rn == rt || (rt_count == 2 && rn == Bits(insn_, 11, 8)))) return false;
        const std::uint32_t base = rn == 15 ? (regs_[15] & ~3U) : regs_[rn];
        const std::uint32_t moved = u ? base + offset : base - offset;
        if (!transfer(p ? moved : base, rt)) return result_.status != StepStatus::Ok;
        if (writeback) regs_[rn] = moved;
        return true;
    }

    bool LoadStoreWord(bool register_offset) {
        const bool byte = Bit(insn_, 22);
        const bool load = Bit(insn_, 20);
        std::uint32_t offset = d_.imm;
        if (register_offset) {
            if (Bits(insn_, 3, 0) == 15) return false;
            offset = ShiftImmediate(regs_[Bits(insn_, 3, 0)], Bits(insn_, 6, 5), Bits(insn_, 11, 7), (nzcv_ & kC) != 0)
                         .value;
        }
        const std::uint32_t size = byte ? 1 : 4;
        return Single(offset, 1, [&](std::uint32_t address, unsigned rt) {
            if (rt == 15 && (byte || (load && !Bit(insn_, 24) && Bit(insn_, 21)))) return false;
            if (!load) return Write(address, size, regs_[rt]);
            std::uint32_t value = 0;
            if (!Read(address, size, value)) return false;
            WriteRegister(rt, value);
            return true;
        });
    }

    bool LoadStoreExtra() {
        const unsigned op = Bits(insn_, 6, 5);
        const bool load = Bit(insn_, 20);
        const bool dual = !load && op != 1;
        std::uint32_t offset = d_.imm;
        if (!Bit(insn_, 22)) {
            if (Bits(insn_, 3, 0) == 15) return false;
            offset = regs_[Bits(insn_, 3, 0)] << (dual ? 0 : Bits(insn_, 11, 8));
        }
        return Single(offset, dual ? 2 : 1, [&](std::uint32_t address, unsigned rt) {
            if (rt == 15) return false;
            std::uint32_t value = 0;
            if (dual) {
                const unsigned second = Bits(insn_, 11, 8);
                std::uint32_t high = 0;
                if (op == 2) {  // LDRD
                    if (!Read(address, 4, value) || !Read(address + 4, 4, high)) return false;
                    regs_[rt] = value;
                    regs_[second] = high;
                    return true;
                }
                const std::uint32_t values[] = {regs_[rt], regs_[second]};
                return WriteWords(address, values, 2);
            }
            if (!load) return Write(address, 2, regs_[rt]);
            if (!Read(address, op == 2 ? 1 : 2, value)) return false;
            if (op == 2) value = static_cast<std::uint32_t>(static_cast<std::int8_t>(value));
            if (op == 3) value = static_cast<std::uint32_t>(static_cast<std::int16_t>(value));
            regs_[rt] = value;
            return true;
        });
    }

    bool Media() {
        const unsigned op1 = Bits(insn_, 24, 20);
        const unsigned op2 = Bits(insn_, 7, 5);
        const unsigned rd = Bits(insn_, 15, 12);
        const unsigned rm = Bits(insn_, 3, 0);
        const unsigned rn = Bits(insn_, 19, 16);
        if (op1 >= 0x10 && op1 <= 0x18) return MediaMultiply(op1, op2, rn, rd, rm);
        if (rd == 15) return false;
        if (op1 >= 0x1A && op1 <= 0x1F && (op2 & 3) == 2 && (op1 & 4) == 0) {  // SBFX
            return ExtractField(rd, rm, true);
        }
        if (op1 >= 0x1E && (op2 & 3) == 2) return ExtractField(rd, rm, false);  // UBFX
        if ((op1 == 0x1C || op1 == 0x1D) && (op2 & 3) == 0) {                   // BFC, BFI
            const unsigned msb = Bits(insn_, 20, 16);
            const unsigned lsb = Bits(insn_, 11, 7);
            if (msb < lsb) return false;
            const auto mask = static_cast<std::uint32_t>(((std::uint64_t{1} << (msb - lsb + 1)) - 1) << lsb);
            const std::uint32_t source = rm == 15 ? 0 : regs_[rm] << lsb;
            regs_[rd] = (regs_[rd] & ~mask) | (source & mask);
            return true;
        }
        if (op1 >= 0x10 || rm == 15) return false;
        const std::uint32_t m = regs_[rm];
        if (op1 < 8) return ParallelArithmetic(op1, op2, rn, rd, m);
        if (op2 == 3) {  // extensions, rn == 15 means no accumulation
            if (Bits(insn_, 9, 8) != 0) return false;
            const std::uint32_t rotated = std::rotr(m, static_cast<int>(Bits(insn_, 11, 10) * 8));
            const std::uint32_t base = rn == 15 ? 0 : regs_[rn];
            switch (op1) {
            case 0x08: regs_[rd] = ExtendBytes(base, rotated, true); break;
            case 0x0A: regs_[rd] = base + static_cast<std::uint32_t>(static_cast<std::int8_t>(rotated)); break;
            case 0x0B: regs_[rd] = base + static_cast<std::uint32_t>(static_cast<std::int16_t>(rotated)); break;
            case 0x0C: regs_[rd] = ExtendBytes(base, rotated, false); break;
            case 0x0E: regs_[rd] = base + (rotated & 0xFF); break;
            case 0x0F: regs_[rd] = base + (rotated & 0xFFFF); break;
            default: return false;
            }
            return true;
        }
        if (op1 == 0x08) {
            if (rn == 15) return false;
            const std::uint32_t n = regs_[rn];
            if (op2 == 5) {  // SEL
                if (Bits(insn_, 11, 8) != 15) return false;
                std::uint32_t mask = 0;
                for (unsigned i = 0; i < 4; ++i)
                    mask |= Bit(nzcv_, 16 + i) ? 0xFFU << (8 * i) : 0;
                regs_[rd] = (n & mask) | (m & ~mask);
                return true;
            }
            if ((op2 & 1) != 0) return false;
            const unsigned amount = Bits(insn_, 11, 7);
            if ((op2 & 2) == 0) {  // PKHBT
                regs_[rd] = (n & 0xFFFF) | ((m << amount) & 0xFFFF0000);
            } else {  // PKHTB
                regs_[rd] =
                    (n & 0xFFFF0000) | (static_cast<std::uint32_t>(Signed(m) >> (amount == 0 ? 31 : amount)) & 0xFFFF);
            }
            return true;
        }
        if ((op2 & 1) == 0) {  // SSAT, USAT
            const unsigned amount = Bits(insn_, 11, 7);
            const std::int64_t value = Bit(insn_, 6) ? Signed(m) >> (amount == 0 ? 31 : amount) : Signed(m << amount);
            const unsigned bits = Bits(insn_, 20, 16);
            if (op1 == 0x0A || op1 == 0x0B) {
                regs_[rd] = SaturateTo(value, bits + 1, true);
            } else if (op1 == 0x0E || op1 == 0x0F) {
                regs_[rd] = SaturateTo(value, bits, false);
            } else {
                return false;
            }
            return true;
        }
        if (op2 == 1 && (op1 == 0x0A || op1 == 0x0E)) {  // SSAT16, USAT16
            if (Bits(insn_, 11, 8) != 15) return false;
            const bool is_signed = op1 == 0x0A;
            const unsigned bits = rn + (is_signed ? 1 : 0);
            const std::uint32_t low = SaturateTo(Half(m, false), bits, is_signed);
            const std::uint32_t high = SaturateTo(Half(m, true), bits, is_signed);
            regs_[rd] = (low & 0xFFFF) | (high << 16);
            return true;
        }
        if (rn != 15 || Bits(insn_, 11, 8) != 15) return false;
        const std::uint32_t reversed = __builtin_bswap32(m);
        if (op1 == 0x0B && op2 == 1) {  // REV
            regs_[rd] = reversed;
        } else if (op1 == 0x0B && op2 == 5) {  // REV16
            regs_[rd] = std::rotr(reversed, 16);
        } else if (op1 == 0x0F && op2 == 5) {  // REVSH
            regs_[rd] = static_cast<std::uint32_t>(Signed(reversed) >> 16);
        } else if (op1 == 0x0F && op2 == 1) {  // RBIT
            std::uint32_t value = 0;
            for (unsigned i = 0; i < 32; ++i)
                value |= ((m >> i) & 1) << (31 - i);
            regs_[rd] = value;
        } else {
            return false;
        }
        return true;
    }

    static std::uint32_t ExtendBytes(std::uint32_t base, std::uint32_t value, bool is_signed) {
        std::uint32_t result = 0;
        for (const unsigned shift : {0U, 16U}) {
            const std::uint32_t byte = value >> shift;
            const std::uint32_t wide =
                is_signed ? static_cast<std::uint32_t>(static_cast<std::int8_t>(byte)) : byte & 0xFF;
            result |= (((base >> shift) + wide) & 0xFFFF) << shift;
        }
        return result;
    }

    std::uint32_t SaturateTo(std::int64_t value, unsigned bits, bool is_signed) {
        const std::int64_t max = (std::int64_t{1} << (is_signed ? bits - 1 : bits)) - 1;
        const std::int64_t min = is_signed ? -max - 1 : 0;
        if (value > max || value < min) {
            nzcv_ |= kQ;
            value = value > max ? max : min;
        }
        return static_cast<std::uint32_t>(value);
    }

    // SMLAD, SMLSD, SMLALD, SMLSLD, SMMLA, SMMLS, USADA8 and their forms without accumulation.
    bool MediaMultiply(unsigned op1, unsigned op2, unsigned rd, unsigned ra, unsigned rn) {
        const unsigned rm = Bits(insn_, 11, 8);
        if (rd == 15 || rm == 15 || rn == 15) return false;
        const std::uint32_t n = regs_[rn];
        const std::uint32_t m = regs_[rm];
        const std::int64_t accumulator = ra == 15 ? 0 : Signed(regs_[ra]);
        if ((op1 == 0x11 || op1 == 0x13) && op2 == 0 && ra == 15 && context_.integer_divide) {
            // ARMv7-A returns zero on divide by zero. Widen the signed
            // dividend so INT_MIN / -1 wraps without signed overflow.
            if (m == 0)
                regs_[rd] = 0;
            else if (op1 == 0x11)
                regs_[rd] = static_cast<std::uint32_t>(std::int64_t{Signed(n)} / Signed(m));
            else
                regs_[rd] = n / m;
            return true;
        }
        if (op1 == 0x18 && op2 == 0) {  // USAD8, USADA8
            std::uint32_t sum = static_cast<std::uint32_t>(accumulator);
            for (unsigned shift = 0; shift < 32; shift += 8) {
                const std::uint32_t a = (n >> shift) & 0xFF;
                const std::uint32_t b = (m >> shift) & 0xFF;
                sum += a > b ? a - b : b - a;
            }
            regs_[rd] = sum;
            return true;
        }
        if (op1 == 0x15 && (op2 <= 1 || (op2 >= 6 && ra != 15))) {  // SMMUL, SMMLA, SMMLS
            const std::int64_t product = std::int64_t{Signed(n)} * Signed(m);
            std::uint64_t value = static_cast<std::uint64_t>(accumulator) << 32;
            value += static_cast<std::uint64_t>(op2 >= 6 ? -product : product);
            if ((op2 & 1) != 0) value += 0x80000000U;
            regs_[rd] = static_cast<std::uint32_t>(value >> 32);
            return true;
        }
        if ((op1 != 0x10 && op1 != 0x14) || op2 > 3) return false;
        const std::uint32_t crossed = (op2 & 1) != 0 ? std::rotr(m, 16) : m;
        const std::int64_t low = std::int64_t{Half(n, false)} * Half(crossed, false);
        const std::int64_t high = std::int64_t{Half(n, true)} * Half(crossed, true);
        const std::int64_t sum = (op2 & 2) != 0 ? low - high : low + high;
        if (op1 == 0x14) {
            if (ra == 15 || ra == rd) return false;
            return AccumulateLong(rd, ra, sum);
        }
        regs_[rd] = Accumulate(sum + accumulator);
        return true;
    }

    // {S,Q,SH,U,UQ,UH}{ADD16,ASX,SAX,SUB16,ADD8,SUB8}
    bool ParallelArithmetic(unsigned op1, unsigned op2, unsigned rn, unsigned rd, std::uint32_t m) {
        const unsigned kind = op1 & 3;
        if (kind == 0 || op2 == 5 || op2 == 6 || rn == 15 || Bits(insn_, 11, 8) != 15) return false;
        const std::uint32_t n = regs_[rn];
        const bool is_signed = op1 < 4;
        const bool bytes = op2 >= 4;
        const unsigned width = bytes ? 8 : 16;
        const std::uint32_t lane_mask = (1U << width) - 1;
        if (op2 == 1 || op2 == 2) m = std::rotr(m, 16);
        std::uint32_t value = 0;
        std::uint32_t ge = 0;
        for (unsigned shift = 0; shift < 32; shift += width) {
            auto a = static_cast<std::int32_t>((n >> shift) & lane_mask);
            auto b = static_cast<std::int32_t>((m >> shift) & lane_mask);
            if (is_signed) {
                const auto sign = static_cast<std::int32_t>(1U << (width - 1));
                a = (a ^ sign) - sign;
                b = (b ^ sign) - sign;
            }
            // ASX subtracts in the low lane and adds in the high one, SAX the other way round.
            const bool subtract = op2 == 1 ? shift == 0 : op2 == 2 ? shift != 0 : op2 == 3 || op2 == 7;
            std::int32_t lane = subtract ? a - b : a + b;
            if (kind == 1) {
                const bool set = is_signed || subtract ? lane >= 0 : lane > static_cast<std::int32_t>(lane_mask);
                if (set) ge |= (bytes ? 1U : 3U) << (shift / 8);
            } else if (kind == 2) {
                const std::int32_t max = static_cast<std::int32_t>(is_signed ? lane_mask >> 1 : lane_mask);
                const std::int32_t min = is_signed ? -max - 1 : 0;
                lane = lane > max ? max : lane < min ? min : lane;
            } else {
                lane >>= 1;
            }
            value |= (static_cast<std::uint32_t>(lane) & lane_mask) << shift;
        }
        if (kind == 1) nzcv_ = (nzcv_ & ~kGe) | (ge << 16);
        regs_[rd] = value;
        return true;
    }

    bool ExtractField(unsigned rd, unsigned rn, bool is_signed) {
        const unsigned width = Bits(insn_, 20, 16) + 1;
        const unsigned lsb = Bits(insn_, 11, 7);
        if (rn == 15 || lsb + width > 32) return false;
        const std::uint32_t left = regs_[rn] << (32 - lsb - width);
        regs_[rd] = is_signed ? static_cast<std::uint32_t>(static_cast<std::int32_t>(left) >> (32 - width))
                              : left >> (32 - width);
        return true;
    }

    bool LoadStoreMultiple() {
        const bool p = Bit(insn_, 24);
        const bool u = Bit(insn_, 23);
        const bool w = Bit(insn_, 21);
        const bool load = Bit(insn_, 20);
        const unsigned rn = Bits(insn_, 19, 16);
        const std::uint32_t list = Bits(insn_, 15, 0);
        if (Bit(insn_, 22) || rn == 15 || list == 0) return false;
        const auto size = static_cast<std::uint32_t>(std::popcount(list)) * 4;
        const std::uint32_t base = regs_[rn];
        std::uint32_t address = u ? base + (p ? 4 : 0) : base - size + (p ? 0 : 4);
        if (load && w && Bit(list, rn)) return false;
        if (!load && w && Bit(list, rn) && (list & ((1U << rn) - 1)) != 0) return false;
        std::uint32_t values[16];
        unsigned count = 0;
        for (unsigned i = 0; i < 16; ++i) {
            if (!Bit(list, i)) continue;
            if (load) {
                std::uint32_t value = 0;
                if (!Read(address, 4, value)) return true;
                WriteRegister(i, value);
                address += 4;
            } else {
                values[count++] = regs_[i];
            }
        }
        if (!load && !WriteWords(address, values, count)) return true;
        if (w) regs_[rn] = u ? base + size : base - size;
        return true;
    }

    // An even version identifies a generation of one monitor slot. Only its owner may attempt
    // the data CAS while odd. No peer scan, locks on ordinary stores or retained host addresses.
    template <class T>
    bool Exclusive() {
        const bool load = Bit(insn_, 20);
        const unsigned rd = Bits(insn_, 15, 12), rt2 = Bits(insn_, 11, 8);
        const auto address = GuestAddress{regs_[Bits(insn_, 19, 16)] + d_.imm};
        const auto a = Value(address);
        auto& r = context_.exclusive;
        if (a & (sizeof(T) - 1)) return Fault(a, load ? AccessType::Read : AccessType::Write);
        auto& version = r.versions[(a >> 3) & ((1U << FA_MONITOR_BITS) - 1)];
        const auto read = context_.read_table[a >> 12];
        const auto write = context_.write_table[a >> 12];
        if (load) {
            const auto before = version.load(std::memory_order_acquire);
            std::uint64_t value = 0;
            if (read) {
                value = LoadAligned<T>(read + a);
            } else {
                const HookScope scope(context_, HookScope::After::Guest);
                if (!host_ || !host_->ReadExclusive(address, sizeof(T), value)) return Fault(a, AccessType::Read);
            }
            // A racing writer changes the version, so the eventual claim will fail.
            r.version = before;
            r.address = address;
            r.size = (before & 1) ? 0 : sizeof(T);
            r.value = static_cast<T>(value);
            regs_[rd] = static_cast<std::uint32_t>(r.value);
            if constexpr (sizeof(T) == 8) regs_[rt2] = value >> 32;
            return true;
        }
        regs_[rd] = 1;
        const bool match = r.address == address && r.size == sizeof(T);
        r.size = 0;
        if (!match || (r.version & 1)) return true;
        auto expected = r.version;
        if (!version.compare_exchange_strong(expected, r.version + 1, std::memory_order_acq_rel)) return true;

        struct Release {
            std::atomic<std::uint64_t>& slot;
            std::uint64_t next;

            ~Release() { slot.store(next, std::memory_order_release); }
        } release{version, expected + 2};

        std::uint64_t value = regs_[insn_ & 15];
        if constexpr (sizeof(T) == 8) value |= std::uint64_t{regs_[rt2]} << 32;
        bool exchanged = false;
        if (write && read == write) {
            T old = static_cast<T>(r.value);
            exchanged = DirectAtomic<T>(write + a).compare_exchange_strong(old, static_cast<T>(value));
        } else {
            const HookScope scope(context_, HookScope::After::Guest);
            if (!host_ || !host_->CompareExchange(address, sizeof(T), r.value, static_cast<T>(value), exchanged)) {
                return Fault(a, AccessType::Write);
            }
        }
        regs_[rd] = !exchanged;
        return true;
    }

    bool TransferNeon() {
        NeonTransfer t{};
        if (!DecodeNeonTransfer(insn_, t)) return false;
        const auto rn = Bits(insn_, 19, 16), rm = insn_ & 15;
        const bool load = Bit(insn_, 21);
        const auto base = regs_[rn];
        if (base & (t.alignment - 1)) {
            Fault(base, load ? AccessType::Read : AccessType::Write);
            return true;
        }
        std::uint32_t buffer[8]{};
        auto* data = reinterpret_cast<std::uint8_t*>(buffer);
        auto* file = reinterpret_cast<std::uint8_t*>(context_.vfp.regs.data());
        const auto size = t.Size();
        const unsigned unit = std::min(4U, t.bytes);
        if (load) {
            for (unsigned i = 0; i < size; i += unit) {
                std::uint32_t value;
                if (!Read(base + i, unit, value)) return true;
                std::memcpy(data + i, &value, unit);
            }
        }
        unsigned at = 0;
        for (unsigned r = 0; r < (t.single ? 1 : t.registers); r++) {
            for (unsigned e = 0; e < (t.single ? 1 : 8 / t.bytes); e++) {
                for (unsigned i = 0; i < t.structures; i++, at += t.bytes) {
                    auto* reg = file + 8 * (t.d + i * t.stride + r);
                    auto* lane = reg + (t.lane + e) * t.bytes;
                    if (t.replicate) {
                        for (unsigned b = 0; b < 8 * t.registers; b += t.bytes)
                            std::memcpy(reg + b, data + at, t.bytes);
                    } else if (load)
                        std::memcpy(lane, data + at, t.bytes);
                    else
                        std::memcpy(data + at, lane, t.bytes);
                }
            }
        }
        if (!load && !WriteWords(base, buffer, size / unit, unit)) return true;
        if (rm != 15) regs_[rn] += rm == 13 ? size : regs_[rm];
        return true;
    }

    // Nothing can fail after the first change of a VFP register, so they are written directly.
    bool Vfp() {
        std::uint32_t* const file = context_.vfp.regs.data();
        const unsigned rt = Bits(insn_, 15, 12);
        const unsigned rn = Bits(insn_, 19, 16);
        const bool load = Bit(insn_, 20);
        const bool wide = Bit(insn_, 8);
        const unsigned d = VfpWord(rt, Bit(insn_, 22), wide);
        if ((insn_ & 0x0F000F1F) == 0x0E000B10 && rt != 15) return NeonMove(context_.vfp, insn_, regs_[rt]);
        switch (Classify(d_)) {
        case Class::VfpData:
        case Class::VfpCompare: return ExecuteVfpData(context_, insn_);
        case Class::VfpMove: {
            std::uint32_t& word = file[VfpMoveWord(insn_)];
            (load ? regs_[rt] : word) = load ? word : regs_[rt];
            return true;
        }
        case Class::VfpMovePair: {
            std::uint32_t* const words = file + VfpWord(Bits(insn_, 3, 0), Bit(insn_, 5), wide);
            if (load) {
                regs_[rt] = words[0];
                regs_[rn] = words[1];
            } else {
                words[0] = regs_[rt];
                words[1] = regs_[rn];
            }
            return true;
        }
        case Class::VfpFlags: nzcv_ = (nzcv_ & 0x0FFFFFFF) | context_.fpscr_nzcv; return true;
        case Class::VfpControl:
            HookScope::RestoreHost(context_);
            if (load) {
                regs_[rt] = context_.vfp.fpscr | context_.fpscr_nzcv;
            } else {
                context_.vfp.fpscr = regs_[rt] & kFpscrMask & 0x0FFFFFFF;
                context_.fpscr_nzcv = regs_[rt] & 0xF0000000;
            }
            return true;
        case Class::VfpSingle: {
            const std::uint32_t address = regs_[rn] + (Bit(insn_, 23) ? d_.imm : 0U - d_.imm);
            VfpTransfer(address, file + d, wide ? 2 : 1, load);
            context_.vfp_result[0] = file[d];
            context_.vfp_result[1] = wide ? file[d + 1] : 0;
            return true;
        }
        case Class::VfpMultiple: {
            const bool up = Bit(insn_, 23);
            const std::uint32_t base = regs_[rn];
            const unsigned count = Bits(insn_, 7, 0) & (wide ? ~1U : ~0U);
            if (VfpTransfer(up ? base : base - d_.imm, file + d, count, load) && Bit(insn_, 21)) {
                regs_[rn] = up ? base + d_.imm : base - d_.imm;
            }
            return true;
        }
        default: return false;
        }
    }

    bool VfpTransfer(std::uint32_t address, std::uint32_t* words, unsigned count, bool load) {
        if (!load) return WriteWords(address, words, count);
        std::uint32_t values[32];
        for (unsigned i = 0; i < count; ++i) {
            if (!Read(address + 4 * i, 4, values[i])) return false;
        }
        std::memcpy(words, values, count * 4);
        return true;
    }

    bool Branch() {
        if (Bit(insn_, 24)) regs_[14] = d_.next;
        Jump(d_.imm);
        return true;
    }

    Context& context_;
    Host* host_;
    const Decoded& d_;
    std::uint32_t insn_;  // d_.word
    std::uint32_t nzcv_;
    std::uint32_t regs_[16];
    StepResult result_;
};

}  // namespace

bool ConditionPassed(std::uint32_t condition, std::uint32_t nzcv) noexcept {
    const bool n = (nzcv & kN) != 0;
    const bool z = (nzcv & kZ) != 0;
    const bool c = (nzcv & kC) != 0;
    const bool v = (nzcv & kV) != 0;
    bool result = true;
    switch (condition >> 1) {
    case 0: result = z; break;
    case 1: result = c; break;
    case 2: result = n; break;
    case 3: result = v; break;
    case 4: result = c && !z; break;
    case 5: result = n == v; break;
    case 6: result = n == v && !z; break;
    default: return true;
    }
    return (condition & 1) != 0 ? !result : result;
}

StepResult ReferenceStep(Context& context, Host* host, const Decoded& instruction) {
    return Stepper(context, host, instruction).Run();
}

}  // namespace fastarm
