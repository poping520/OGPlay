#include "code.h"
#include "transfer.h"
#include "simd.h"
#include "vfp.h"

#include <xbyak/xbyak.h>

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string>

#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif

namespace fastarm::jit {
namespace {
using namespace Xbyak;
using x64::Cc;
using x64::Forward;

struct Features {
    unsigned a, b, c, d;
};

Features Cpuid(unsigned leaf) {
#ifdef _MSC_VER
    int r[4];
    __cpuidex(r, static_cast<int>(leaf), 0);
    return {unsigned(r[0]), unsigned(r[1]), unsigned(r[2]), unsigned(r[3])};
#else
    Features r;
    __cpuid_count(leaf, 0, r.a, r.b, r.c, r.d);
    return r;
#endif
}

#ifndef __APPLE__
bool AvxState() {
    if (!Bit(Cpuid(1).c, 27)) return false;
#ifdef _MSC_VER
    return (_xgetbv(0) & 6) == 6;
#else
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (lo & 6) == 6;
#endif
}
#endif

void CheckCpu() {
    const auto extended = Cpuid(0).a >= 7 ? Cpuid(7).b : 0U;
    const auto amd = Cpuid(0x80000000).a >= 0x80000001 ? Cpuid(0x80000001).c : 0U;
    std::string missing;
    if (!Bit(extended, 5)) missing += " AVX2";
    if (!Bit(extended, 3)) missing += " BMI1";
    if (!Bit(extended, 8)) missing += " BMI2";
    if (!Bit(amd, 5)) missing += " LZCNT";
#ifndef __APPLE__  // Rosetta supports VEX but does not expose XGETBV.
    if (!AvxState()) missing += " OS AVX state";
#endif
    if (!missing.empty()) throw std::runtime_error("FastArm JIT missing CPU features:" + missing);
}

// RIP-relative, shared by all traces. The sign masks are read as 128-bit operands.
struct Constants {
    std::uint64_t sign[2] = {0x80000000, 1ULL << 63};
    std::uint64_t magnitude[2] = {0x7FFFFFFF, (1ULL << 63) - 1};
    std::uint64_t minimum[2] = {0x00800000, 0x0010000000000000};
    std::uint64_t lower[2] = {0xBF800000, 0xBFF0000000000000};  // -1
    std::uint64_t upper[2] = {0x4F800000, 0x41F0000000000000};  // 2^32
    // CF + 2*ZF indexes greater, less, equal, unordered. Keep both flag encodings.
    std::uint32_t nzcv[4] = {0x20000000, 0x80000000, 0x60000000, 0x30000000};
    std::uint16_t canonical[4] = {0x0100, 0x8000, 0x4100, 0x0101};
};

// Xbyak writes into caller storage, never into executable memory.
using Scratch = std::array<std::byte, kMaxTraceBytes>;

struct Assembler : x64::SimdEmitter {
    explicit Assembler(Scratch& scratch) : SimdEmitter(scratch.size(), scratch.data()) {}

    void Finish(CodeBuffer& code) {
        nop((0U - getSize()) % kCodeAlignment);
        ready();
        code.bytes = {getCode<const std::byte*>(), getSize()};
    }

    static bool Fixed(unsigned r) { return r <= 5 || r == 13; }

    Reg32 Guest(unsigned r) const {
        const Reg32 regs[] = {edi, esi, r8d, r9d, r10d, r14d};
        return r == 13 ? ebp : regs[r];
    }

    Address Slot(unsigned r) const { return dword[rbx + 4 * r]; }

    void Copy(Reg32 dst, Reg32 src) {
        if (dst != src) mov(dst, src);
    }

    void Read(Reg32 dst, unsigned r) {
        if (Fixed(r))
            Copy(dst, Guest(r));
        else
            mov(dst, Slot(r));
    }

    void Write(unsigned r, Reg32 src) {
        if (r == 15)
            Copy(edx, src);
        else if (Fixed(r))
            Copy(Guest(r), src);
        else
            mov(Slot(r), src);
    }

    void Immediate(unsigned r, unsigned value) {
        if (Fixed(r))
            mov(Guest(r), value);
        else
            mov(Slot(r), value);
    }

    // Stack top holds the execution base and the jump table throughout a visit.
    Stubs Common() {
        const Reg64 saved[] = {
            rbx, rbp, r12, r13, r14, r15,
#ifdef _WIN32
            rdi, rsi,
#endif
        };
        for (auto r : saved)
            push(r);
#ifdef _WIN32
        push(r9);
        push(r8);
        mov(rbx, rcx);
        mov(r11, rdx);
#else
        push(rcx);
        push(rdx);
        mov(rbx, rdi);
        mov(r11, rsi);
#endif
        mov(r12, ptr[rbx + FA_CTX_READ_TABLE]);
        mov(r13, ptr[rbx + FA_CTX_WRITE_TABLE]);
        mov(r15, ptr[rbx + FA_CTX_BUDGET]);
        // AH[7,6,0] = N,Z,C in SAHF positions, AL = V.
        mov(edx, ptr[rbx + FA_CTX_NZCV]);
        mov(eax, edx);
        shr(eax, 16);
        and_(eax, 0xC000);
        bt(edx, 29);
        setc(cl);
        or_(ah, cl);
        bt(edx, 28);
        setc(al);
        for (unsigned r = 0; r < 15; ++r)
            if (Fixed(r)) mov(Guest(r), Slot(r));
        jmp(r11);

        Stubs stubs{};
        stubs.indirect = static_cast<unsigned>(getSize());
        Label miss, save;
        static_assert(kJumpBits == 16);
        mov(ecx, edx);
        shr(ecx, FA_JUMP_CACHE_FOLD);
        xor_(ecx, edx);
        shr(ecx, 1);
        movzx(ecx, cx);
        mov(r11, ptr[rsp + 8]);
        mov(rcx, ptr[r11 + rcx * 8]);  // one acquire load on x86
        cmp(ecx, edx);
        jne(miss);
        shr(rcx, 32);
        add(rcx, ptr[rsp]);
        jmp(rcx);
        L(miss);
        xor_(ecx, ecx);
        jmp(save);

        stubs.leave = static_cast<unsigned>(getSize());
        add(rcx, ptr[rsp]);
        L(save);
        mov(Slot(15), edx);
        for (unsigned r = 0; r < 15; ++r)
            if (Fixed(r)) mov(Slot(r), Guest(r));
        mov(ptr[rbx + FA_CTX_BUDGET], r15);
        movzx(edx, ah);
        shl(eax, 28);
        mov(edi, edx);
        and_(edi, 1);
        shl(edi, 29);
        and_(edx, 0xC0);
        shl(edx, 24);
        or_(eax, edi);
        or_(eax, edx);
        and_(dword[rbx + FA_CTX_NZCV], 0x0FFFFFFF);
        or_(ptr[rbx + FA_CTX_NZCV], eax);
        mov(rax, rcx);
        add(rsp, 16);
        for (auto i = std::size(saved); i-- > 0;)
            pop(saved[i]);
        ret();
        Exclusive(stubs);
        Environment(stubs);
        stubs.constants = static_cast<unsigned>(getSize());
        constexpr Constants constants;
        db(reinterpret_cast<const std::uint8_t*>(&constants), sizeof(constants));
        return stubs;
    }

    // Only volatile integer temporaries. CF requests reference execution.
    void Environment(Stubs& stubs) {
        const auto active = byte[rbx + FA_CTX_VFP_ACTIVE];
        const auto fpscr = dword[rbx + FA_CTX_FPSCR];
        const auto flags = dword[rbx + FA_CTX_FPSCR_NZCV];
        const auto temp = dword[rbx + FA_CTX_HOST_FPSR];
        Label fail, complete, done;
        stubs.vfp = static_cast<unsigned>(getSize());
        mov(edx, fpscr);
        bt(edx, 24);
        jc(fail);
        Label install, first, load;
        mov(r11d, 1);
        shr(edx, 22);
        and_(edx, 3);
        jnz(first);
        mov(r11b, 3);
        L(first);
        // Map RMode 0,1,2,3 to MXCSR.RC 0,2,1,3.
        imul(edx, edx, 5 << 12);
        and_(edx, 3 << 13);
        jmp(install);

        stubs.neon = static_cast<unsigned>(getSize());
        mov(r11d, 2);
        test(fpscr, 7U << 22);  // scalar is compatible only with RN and FZ clear
        jnz(load);
        inc(r11d);
        L(load);
        xor_(edx, edx);
        L(install);
        Label fresh, apply;
        cmp(active, 0);
        je(fresh);
        vstmxcsr(temp);
        mov(ecx, temp);
        and_(ecx, 0x3F);
        or_(edx, ecx);
        jmp(apply);
        L(fresh);
        vstmxcsr(ptr[rbx + FA_CTX_HOST_FPCR]);
        L(apply);
        or_(edx, 0x1F80);  // mask exceptions, DAZ and FTZ off, CF clear
        mov(temp, edx);
        vldmxcsr(temp);
        mov(active, r11b);
        L(fail);
        ret();

        stubs.vmrs = static_cast<unsigned>(getSize());
        mov(edx, fpscr);
        or_(edx, flags);
        cmp(active, 0);
        je(complete);
        stmxcsr(temp);
        mov(ecx, temp);
        mov(r11d, ecx);
        and_(r11d, 1);
        shr(ecx, 1);
        and_(ecx, 0x1E);
        or_(edx, r11d);
        or_(edx, ecx);
        L(complete);
        ret();

        stubs.vmsr = static_cast<unsigned>(getSize());
        mov(ecx, fpscr);
        xor_(ecx, edx);
        test(ecx, kFpscrControl | kFpscrLength | (3U << 20));
        jz(done);
        stc();
        ret();
        L(done);
        mov(ecx, edx);
        and_(edx, 0xF0000000);
        mov(flags, edx);
        and_(ecx, kFpscrMask & 0x0FFFFFFF);
        mov(fpscr, ecx);
        cmp(active, 0);
        je(complete);
        stmxcsr(temp);
        and_(temp, ~0x3FU);
        ldmxcsr(temp);
        ret();
    }

    // EDX = address in, word/status out. R11D = desired word. CF requests
    // redispatch via the caller's slow site, with all guest state still intact.
    void Exclusive(Stubs& stubs) {
        constexpr unsigned slot_mask = ((1U << FA_MONITOR_BITS) - 1) << 3;
        Label slow, unmapped, failed, stale, finish;
        stubs.ldrex = static_cast<unsigned>(getSize());
        test(dl, 3);
        jnz(slow);
        mov(ecx, edx);
        shr(ecx, AddressSpace::kPageBits);
        mov(r11, ptr[r12 + rcx * 8]);
        test(r11, r11);
        jz(slow);
        mov(ecx, edx);
        and_(ecx, slot_mask);
        add(rcx, ptr[rbx + FA_CTX_MONITOR]);
        mov(rcx, ptr[rcx]);  // acquire before the data load on x86
        mov(ptr[rbx + FA_CTX_ADDRESS], edx);
        mov(edx, ptr[r11 + rdx]);
        mov(ptr[rbx + FA_CTX_VERSION], rcx);
        mov(ptr[rbx + FA_CTX_EXPECTED], rdx);
        not_(ecx);
        and_(ecx, 1);
        shl(ecx, 2);  // width four only for an even version, CF is clear
        mov(ptr[rbx + FA_CTX_SIZE], ecx);
        ret();

        L(unmapped);
        pop(rax);
        L(slow);
        stc();
        ret();

        stubs.strex = static_cast<unsigned>(getSize());
        test(dl, 3);
        jnz(slow);
        cmp(ptr[rbx + FA_CTX_ADDRESS], edx);
        jne(failed, T_NEAR);
        cmp(dword[rbx + FA_CTX_SIZE], 4);
        jne(failed);
        push(rax);  // CMPXCHG borrows AX, including canonical NZCV
        mov(ecx, edx);
        shr(ecx, AddressSpace::kPageBits);
        mov(rax, ptr[r13 + rcx * 8]);
        test(rax, rax);
        jz(unmapped);
        cmp(rax, ptr[r12 + rcx * 8]);
        jne(unmapped);
        lea(rcx, ptr[rax + rdx]);
        and_(edx, slot_mask);
        add(rdx, ptr[rbx + FA_CTX_MONITOR]);
        push(r15);
        mov(rax, ptr[rbx + FA_CTX_VERSION]);
        lea(r15, ptr[rax + 1]);
        lock();
        cmpxchg(qword[rdx], r15);
        jne(stale);
        mov(eax, ptr[rbx + FA_CTX_EXPECTED]);
        lock();
        cmpxchg(dword[rcx], r11d);
        setne(cl);
        inc(r15);
        mov(ptr[rdx], r15);  // release even on data mismatch
        movzx(edx, cl);
        pop(r15);
        pop(rax);
        jmp(finish);
        L(stale);
        pop(r15);
        pop(rax);
        L(failed);
        mov(edx, 1);
        L(finish);
        mov(dword[rbx + FA_CTX_SIZE], 0);
        clc();
        ret();
    }
};

struct Cold {
    x64::VectorExit vector;
    unsigned check = 0, slow = 0, guard = 0;
    unsigned resume = 0, patch = 0;
    unsigned enter = 0;
    bool unconditional = false, chain = false, redispatch = false, retry = false;

    // Chained members need no branch. A failed guard can have no continuation.
    bool HasSlowSite() const { return enter || slow || resume || vector.fail.count; }
};

struct Emitter : Assembler {
    using Assembler::Assembler;
    using SimdEmitter::Resolve;

    Block* block;
    Stubs stubs;
    unsigned start;
    bool flags_ready = false, compare_ready = false;
    enum class Mode { Unknown, Scalar, Neon };
    Mode mode = Mode::Unknown;

    unsigned Here() const { return start + static_cast<unsigned>(getSize()); }

    // These forward rel32 fields have one user each. Resolve them in scratch
    // storage without allocating an Xbyak label and map entries per branch.
    void Resolve(unsigned field) {
        if (field) rewrite(field - start, PatchValue(field, Here()), 4);
    }

    const void* Target(unsigned offset) const {
        return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(getCode()) + offset - start);
    }

    void Stub(unsigned offset) {
        // Resolve relative to the scratch buffer. Only the displacement survives publication.
        jmp(Target(offset), T_NEAR);
    }

    unsigned first_site = 0, site_count = 0;

    void Leave(Site site) {
        // Logical offsets stay contiguous across tails, so SlowNext always
        // advances one slot. Each group fits in the reach of a short jump.
        constexpr unsigned group = 128 / kSiteBytes;
        const auto index = static_cast<unsigned>(block->sites.size());
        site.offset = first_site + index * kSiteBytes;
        block->sites.push_back(site);
        // With just a budget and one exit, two immediate offsets are
        // smaller than a shared tail. Keep a full simple trace in 1 KiB.
        if (site_count == 2) {
            mov(ecx, site.offset);
            Stub(stubs.leave);
            return;
        }
        const unsigned member = index % group;
        const unsigned remaining = std::min<unsigned>(group - member, site_count - index);
        const auto* tail = getCurr() + remaining * kSiteBytes;
        mov(cl, member * kSiteBytes);
        jmp(tail, T_SHORT);
        if (remaining == 1) {
            movzx(ecx, cl);
            add(ecx, site.offset - member * kSiteBytes);
            Stub(stubs.leave);
        }
    }

    void Link(Cold& cold, bool local) {
        if (local) {
            jmp(getCode(), T_AUTO);
            return;
        }
        nop((3 - Here()) & 3);
        cold.patch = Here() + 1;
        jmp(getCurr(), T_NEAR);
    }

    // Arithmetic saves AX without disturbing the next Jcc. CMP AL, -127
    // recreates OF from V without changing AL. SAHF leaves OF alone.
    Cc BranchCondition(unsigned cond) {
        // UCOMIS sets CF, ZF and PF together for unordered. ARM treats
        // that as VS, LT and LE. Other predicates use canonical AX.
        if (compare_ready) {
            switch (cond) {
            case 6: return Cc::P;
            case 7: return Cc::NP;
            case 10: return Cc::AE;
            case 11: return Cc::B;
            case 12: return Cc::A;
            case 13: return Cc::BE;
            }
        }
        if (!flags_ready) {
            if (ConditionReads(cond) & kFlagV) cmp(al, 0x81);
            if (cond != 6 && cond != 7) sahf();
        }
        if (cond == 8 || cond == 9) cmc();
        static constexpr Cc codes[] = {Cc::E,  Cc::NE, Cc::B,  Cc::AE, Cc::S, Cc::NS, Cc::O,
                                       Cc::NO, Cc::A,  Cc::BE, Cc::GE, Cc::L, Cc::G,  Cc::LE};
        return codes[cond];
    }

    void BackEdge(Cc cc, unsigned entry) {
        const int disp = static_cast<int>(entry) - static_cast<int>(getSize());
        const bool large = disp - 2 < -128;
        JccOpcode(cc, large);
        if (large)
            dd(disp - 6);
        else
            db(disp - 2);
    }

    // If requested, capture carry before the ALU overwrites CF. The caller
    // will replace NZ as well. Arithmetic shifts by 31 and 32 have equal
    // results but different carry bits.
    void Shift(Reg32 value, unsigned type, unsigned amount, bool carry = false) {
        const auto bits = static_cast<std::uint8_t>(amount);
        if (type == 0 && !bits) return;
        if (bits) {
            switch (type) {
            case 0: shl(value, bits); break;
            case 1: shr(value, bits); break;
            case 2: sar(value, bits); break;
            case 3: ror(value, bits); break;
            }
        } else if (type == 3) {
            sahf();
            rcr(value, 1);
        } else {
            if (carry) {
                bt(value, 31);
                setc(ah);
            }
            if (type == 1)
                xor_(value, value);
            else
                sar(value, 31);
            return;
        }
        if (carry) setc(ah);
    }

    void VariableShift(const DataFields& f, unsigned rs, bool carry) {
        Read(r11d, f.rm);
        if (Fixed(rs))
            movzx(ecx, Guest(rs).cvt8());
        else
            movzx(ecx, byte[rbx + 4 * rs]);
        Forward done, small;
        test(ecx, ecx);
        Jump(Cc::E, done);  // zero preserves both the operand and the original carry
        if (f.shift_type == 3) {
            ror(r11d, cl);
            if (carry) bt(r11d, 31);  // nonzero multiples of 32 too
        } else {
            cmp(ecx, 32);
            Jump(Cc::B, small);
            if (f.shift_type == 2) {
                sar(r11d, 31);
                if (carry) bt(r11d, 31);
            } else {
                if (carry) {
                    setz(ah);
                    bt(r11d, f.shift_type == 0 ? 0 : 31);
                    setc(cl);
                    and_(ah, cl);
                }
                xor_(r11d, r11d);
            }
            if (carry && f.shift_type == 2) setc(ah);
            db(0xEB);  // JMP rel8
            Refer(done, 1);
            Resolve(small);
            if (f.shift_type == 0)
                shl(r11d, cl);
            else if (f.shift_type == 1)
                shr(r11d, cl);
            else
                sar(r11d, cl);
        }
        if (carry) setc(ah);
        Resolve(done);
        mov(ecx, r11d);
    }

    void LogicalFlags(Reg32 result, unsigned live) {
        if (!(live & kFlagNZ)) return;
        if (live & kFlagC) {
            mov(cl, ah);
            and_(cl, 1);
        }
        test(result, result);
        lahf();
        if (live & kFlagC) or_(ah, cl);
    }

    template <class Operand2>
    void Alu(unsigned op, Reg32 dst, const Operand2& rhs) {
        switch (op) {
        case 0:
        case 8:
        case 14: and_(dst, rhs); break;
        case 1:
        case 9: xor_(dst, rhs); break;
        case 2:
        case 3: sub(dst, rhs); break;
        case 4:
        case 11: add(dst, rhs); break;
        case 5:
            sahf();
            adc(dst, rhs);
            break;
        case 6:
        case 7:
            sahf();
            cmc();
            sbb(dst, rhs);
            break;
        case 10: cmp(dst, rhs); break;
        case 12: or_(dst, rhs); break;
        }
    }

    void Data(const Instruction& insn) {
        const DataFields f(insn.word);
        const unsigned live = f.s ? insn.live_flags : 0;
        if (f.Compare() && !live) return;
        const bool carry = f.Logical() && (live & kFlagC) && ((FlagWrites(insn) & kFlagC) || f.register_shift);
        const bool reverse = f.opcode == 3 || f.opcode == 7;
        const bool invert = f.opcode == 14 || f.opcode == 15 || insn.inverted;
        const bool plain = f.PlainRegister() && f.rm != 15 && !invert;
        const bool alias = plain && f.rd == f.rm && f.rd != f.rn;
        const auto dst = !f.Compare() && Fixed(f.rd) && !alias && !reverse ? Guest(f.rd) : edx;
        const auto imm = invert ? ~insn.imm : insn.imm;

        // Three-operand additions need no intermediate copy, even when Rd aliases Rm.
        if (!live && f.opcode == 4 && !f.immediate && !f.register_shift && !invert && !f.shift_type &&
            f.shift_amount <= 3 && f.rm != 15 && f.rn != 15 && (Fixed(f.rn) || Fixed(f.rm))) {
            const auto out = Fixed(f.rd) ? Guest(f.rd) : edx;
            if (!Fixed(f.rn)) Read(edx, f.rn);
            if (!Fixed(f.rm)) Read(edx, f.rm);
            const auto base = Fixed(f.rn) ? Guest(f.rn).cvt64() : rdx;
            const auto index = Fixed(f.rm) ? Guest(f.rm).cvt64() : rdx;
            lea(out, ptr[base + index * (1 << f.shift_amount)]);
            Write(f.rd, out);
            return;
        }
        if (!live && (f.opcode == 2 || f.opcode == 4) && f.immediate && Fixed(f.rn) && f.rn != f.rd) {
            const auto displacement = static_cast<std::int32_t>(f.opcode == 4 ? imm : 0U - imm);
            lea(dst, ptr[Guest(f.rn).cvt64() + displacement]);
            Write(f.rd, dst);
            return;
        }
        if (!live && !f.UsesRn() && !Fixed(f.rd) && f.rd != 15) {
            if (f.immediate) {
                Immediate(f.rd, imm);
                return;
            }
            if (plain && Fixed(f.rm)) {
                Write(f.rd, Guest(f.rm));
                return;
            }
        }
        if (f.immediate) {
            if (carry) mov(ah, insn.imm >> 31);
        } else if (!plain) {
            if (f.register_shift)
                VariableShift(f, Bits(insn.word, 11, 8), carry);
            else {
                if (f.rm == 15)
                    mov(ecx, insn.pc_operand);
                else
                    Read(ecx, f.rm);
                Shift(ecx, f.shift_type, f.shift_amount, carry);
            }
            if (invert) not_(ecx);
        }

        if (!f.UsesRn() || reverse) {
            if (f.immediate)
                mov(dst, imm);
            else if (plain)
                Read(dst, f.rm);
            else
                mov(dst, ecx);
            if (reverse) {
                if (Fixed(f.rn))
                    Alu(f.opcode, dst, Guest(f.rn));
                else
                    Alu(f.opcode, dst, Slot(f.rn));
            }
        } else {
            const auto left = f.opcode == 10 && Fixed(f.rn) ? Guest(f.rn) : dst;
            if (f.rn == 15)
                mov(left, insn.pc_operand);
            else
                Read(left, f.rn);
            if (f.immediate)
                Alu(f.opcode, left, imm);
            else if (!plain)
                Alu(f.opcode, left, ecx);
            else if (Fixed(f.rm))
                Alu(f.opcode, left, Guest(f.rm));
            else
                Alu(f.opcode, left, Slot(f.rm));
        }
        if (!f.Compare()) Write(f.rd, dst);
        if (f.Logical()) {
            LogicalFlags(dst, live);
        } else if (live) {
            const bool subtract = f.opcode == 2 || f.opcode == 6 || f.opcode == 10 || reverse;
            if (subtract && (live & kFlagC)) cmc();
            if (live & (kFlagNZ | kFlagC)) lahf();
            if (live & kFlagV) seto(al);
            flags_ready = true;
        }
    }

    void SetQOnOverflow() {
        Forward done;
        Jump(Cc::NO, done);
        or_(dword[rbx + FA_CTX_NZCV], 1U << 27);
        Resolve(done);
    }

    void Saturate(unsigned w) {
        const bool u = Bit(w, 22);
        const unsigned bits = Bits(w, 20, 16);
        Shift(edx, Bit(w, 6) ? 2 : 0, Bits(w, 11, 7));
        if (!u && bits == 31) return;
        const unsigned high = (1U << bits) - 1;
        const unsigned low = u ? 0 : ~high;
        Forward done;
        mov(ecx, edx);
        if (low) sub(ecx, low);
        cmp(ecx, high - low);
        Jump(Cc::BE, done);
        mov(ecx, low);
        test(edx, edx);
        mov(edx, high);
        cmovs(edx, ecx);
        or_(dword[rbx + FA_CTX_NZCV], 1U << 27);
        Resolve(done);
    }

    void Multiply(const Instruction& insn) {
        const unsigned w = insn.word, n = Bits(w, 19, 16), d = Bits(w, 15, 12);
        Read(edx, w & 15);
        Read(ecx, Bits(w, 11, 8));
        switch (insn.cls) {
        case Class::Multiply:
            imul(edx, ecx);
            if (Bit(w, 21)) {
                Read(ecx, d);
                if (Bit(w, 22)) neg(edx);
                add(edx, ecx);
            }
            if (Bit(w, 20)) LogicalFlags(edx, insn.live_flags);
            break;
        case Class::MultiplyLong:
        case Class::HighMultiply:
            if (Bit(w, 22) || insn.cls == Class::HighMultiply) {
                movsxd(rdx, edx);
                movsxd(rcx, ecx);
            }
            imul(rdx, rcx);
            if (insn.cls == Class::MultiplyLong) {
                if (Bit(w, 21)) {
                    Read(r11d, n);
                    Read(ecx, d);
                    shl(r11, 32);
                    or_(rcx, r11);
                    add(rdx, rcx);
                }
                Write(d, edx);
            }
            shr(rdx, 32);
            break;
        case Class::HalfMultiply: {
            const unsigned op = Bits(w, 22, 21);
            if (Bit(w, 6))
                sar(ecx, 16);
            else
                movsx(ecx, cx);
            if (op == 1) {
                movsxd(rcx, ecx);
                movsxd(rdx, edx);
                imul(rdx, rcx);
                shr(rdx, 16);
            } else {
                if (Bit(w, 5))
                    sar(edx, 16);
                else
                    movsx(edx, dx);
                imul(edx, ecx);
            }
            if (op == 0 || (op == 1 && !Bit(w, 5))) {
                Read(ecx, d);
                add(edx, ecx);
                SetQOnOverflow();
            }
            break;
        }
        default: throw std::logic_error("unexpected multiply");
        }
        Write(n, edx);
    }

    void Unary(unsigned w) {
        if (!Bit(w, 26)) {
            lzcnt(edx, edx);
        } else if (Bit(w, 7)) {
            bswap(edx);
            if (Bit(w, 22))
                sar(edx, 16);
            else
                rol(edx, 16);
        } else {
            bswap(edx);
            if (!Bit(w, 22)) return;
            for (unsigned bits : {1U, 2U, 4U}) {
                const auto mask = UINT32_MAX / ((1U << bits) + 1);
                mov(ecx, edx);
                shr(edx, static_cast<std::uint8_t>(bits));
                and_(ecx, mask);
                and_(edx, mask);
                shl(ecx, static_cast<std::uint8_t>(bits));
                or_(edx, ecx);
            }
        }
    }

    void Other(const Instruction& insn) {
        const unsigned w = insn.word, n = Bits(w, 19, 16), d = Bits(w, 15, 12), m = w & 15;
        const auto amount = static_cast<std::uint8_t>(Bits(w, 11, 7));
        switch (insn.cls) {
        case Class::MoveWide: {
            const auto imm = (n << 12) | (w & 0xFFF);
            if (!Bit(w, 22)) {
                Immediate(d, imm);
                return;
            }
            const auto dst = Fixed(d) ? Guest(d) : edx;
            Read(dst, d);
            movzx(dst, dst.cvt16());
            or_(dst, imm << 16);
            Write(d, dst);
            return;
        }
        case Class::Unary:
            Read(edx, m);
            Unary(w);
            break;
        case Class::Saturate:
            Read(edx, m);
            Saturate(w);
            break;
        case Class::Extend:
            if (n == 15 && Fixed(d) && Fixed(m) && Bit(w, 22) && !Bits(w, 11, 10)) {
                if (Bit(w, 20))
                    movzx(Guest(d), Guest(m).cvt16());
                else
                    movzx(Guest(d), Guest(m).cvt8());
                return;
            }
            Read(edx, m);
            if (const auto rotate = Bits(w, 11, 10)) ror(edx, static_cast<std::uint8_t>(rotate * 8));
            if (Bit(w, 22)) {
                if (Bit(w, 20))
                    movzx(edx, dx);
                else
                    movzx(edx, dl);
            } else {
                if (Bit(w, 20))
                    movsx(edx, dx);
                else
                    movsx(edx, dl);
            }
            if (n != 15) {
                if (Fixed(n))
                    add(edx, Guest(n));
                else
                    add(edx, Slot(n));
            }
            break;
        case Class::Pack:
            Read(edx, m);
            Read(ecx, n);
            if (Bit(w, 6)) {
                Shift(edx, 2, amount);
                mov(cx, dx);
                mov(edx, ecx);
            } else {
                Shift(edx, 0, amount);
                mov(dx, cx);
            }
            break;
        case Class::ExtractField: {
            Read(edx, m);
            const auto right = 31 - Bits(w, 20, 16);
            if (right > amount) shl(edx, static_cast<std::uint8_t>(right - amount));
            if (right) Shift(edx, Bit(w, 22) ? 1 : 2, right);
            break;
        }
        case Class::InsertField: {
            const auto mask = (UINT32_MAX >> (31 - Bits(w, 20, 16))) & (UINT32_MAX << amount);
            Read(edx, d);
            and_(edx, ~mask);
            if (m != 15) {
                Read(ecx, m);
                if (amount) shl(ecx, amount);
                and_(ecx, mask);
                or_(edx, ecx);
            }
            break;
        }
        case Class::ThreadPointer: mov(edx, ptr[rbx + FA_CTX_THREAD_POINTER]); break;
        case Class::Barrier:
            switch (Bits(w, 7, 4)) {
            case 1: mov(dword[rbx + FA_CTX_SIZE], 0); break;
            case 4:
            case 5: mfence(); break;
            case 6: break;
            default: throw std::logic_error("unexpected barrier");
            }
            return;
        default: throw std::logic_error("unexpected integer class");
        }
        Write(d, edx);
    }

    // The guest address is already wrapped. R11D may hold pending writeback.
    // The page bias in RCX can be used directly with RDX for a single transfer.
    void CheckPage(bool load, unsigned size, Cold& exit, Reg32 address, unsigned align = 0, unsigned aligned = 0,
                   bool mixed = false) {
        if (!align) align = std::min<unsigned>(size, 4);
        // Check the last alignment unit touched. Its low bits also test the
        // strictest member, even when the first byte precedes it by an odd gap.
        const unsigned last = aligned + ((size - 1 - aligned) & ~(align - 1));
        if (last) {
            mov(ecx, address);
            and_(ecx, AddressSpace::kPageSize - 1);
            add(ecx, last);
            test(ecx, ~(AddressSpace::kPageSize - align));
            jnz(getCurr());
            exit.check = Here() - 4;
        } else if (align > 1) {
            test(address.cvt8(), align - 1);
            jnz(getCurr());
            exit.check = Here() - 4;
        }
        const auto page = mixed ? r11d : ecx;
        mov(page, address);
        shr(page, AddressSpace::kPageBits);
        mov(rcx, ptr[(load ? r12 : r13) + page.cvt64() * 8]);
        if (mixed) {
            cmp(rcx, ptr[(load ? r13 : r12) + r11 * 8]);
            jne(getCurr());
            exit.enter = Here() - 4;
        }
        test(rcx, rcx);
        jz(getCurr());
        exit.slow = Here() - 4;
    }

    static bool Word(const Instruction& insn, unsigned rn, bool load) {
        const auto w = insn.word;
        return insn.cls == Class::Single && insn.flow == Flow::Next && !insn.it_state && !insn.it && w >> 28 == 14 &&
               !Bit(w, 25) && Bit(w, 24) && !Bit(w, 22) && !Bit(w, 21) && Bit(w, 20) == load && Bits(w, 19, 16) == rn &&
               (!load || Bits(w, 15, 12) != rn);
    }

    struct Group {
        unsigned last = 0;
        std::uint64_t members = 0;
        int low;
        int offsets[kMaxTraceInstructions];
    };

    // One live pointer per trace position. Adjacent members preserve RCX,
    // while intervening instructions may use all of the scratch registers.
    bool GroupAccess(Group& group, const Trace& trace, unsigned i, Cold& exit) {
        static_assert(kMaxTraceInstructions <= 64);
        const auto bit = std::uint64_t{1} << i;
        if (group.members & bit) {
            if (!(group.members & (bit >> 1))) mov(rcx, ptr[rbx + FA_CTX_GROUP_BASE]);
            return true;
        }
        const auto& insn = trace.instructions[i];
        const unsigned rn = Bits(insn.word, 19, 16);
        if (!block->group_transfers || group.last > i || rn == 15 || insn.it_state || insn.word >> 28 != 14)
            return false;
        const auto t = Describe(insn);
        if (!t.size) return false;
        unsigned last = i;
        auto members = bit;
        int low = t.offset, high = low + t.size, delta = 0;
        int aligned = low, align = std::min<int>(t.scale, 4);
        bool mixed = false;
        const bool vfp = insn.cls == Class::VfpSingle;
        bool simple = vfp || Word(insn, rn, t.load);
        for (unsigned j = i + 1; j < trace.count; ++j) {
            if (!Adjust(trace.instructions[j - 1], rn, delta)) break;
            const auto& next = trace.instructions[j];
            if (Bits(next.word, 19, 16) != rn || next.it_state || next.word >> 28 != 14 || !IsTransfer(next.cls))
                continue;
            auto m = Describe(next);
            if (!m.size) continue;
            m.offset += delta;
            const int begin = std::min<int>(low, m.offset), end = std::max<int>(high, m.offset + m.size);
            const int required = std::min<int>(m.scale, 4);
            if (end - begin > 96 || ((m.offset - aligned) & (std::min<int>(align, required) - 1))) break;
            if (required > align) {
                align = required;
                aligned = m.offset;
            }
            low = begin;
            high = end;
            mixed |= m.load != t.load;
            simple = simple && j == last + 1 && !mixed &&
                     (vfp ? next.cls == Class::VfpSingle && m.size == t.size : Word(next, rn, t.load));
            last = j;
            members |= std::uint64_t{1} << j;
            group.offsets[j] = m.offset;
        }
        if (last == i || simple) return false;  // keep Words and VfpSingles
        group.last = last;
        group.members = members;
        group.low = low;
        group.offsets[i] = t.offset;
        if (low && Fixed(rn))
            lea(edx, ptr[Guest(rn).cvt64() + low]);
        else {
            Read(edx, rn);
            if (low) add(edx, static_cast<unsigned>(low));
        }
        CheckPage(t.load, high - low, exit, edx, align, aligned - low, mixed);
        add(rcx, rdx);
        mov(ptr[rbx + FA_CTX_GROUP_BASE], rcx);
        exit.retry = true;
        return true;
    }

    void Transfer(bool load, unsigned r, const RegExp& address, unsigned size = 4, bool sign = false) {
        const auto reg = Fixed(r) ? Guest(r) : edx;
        if (load) {
            if (size == 4)
                mov(reg, ptr[address]);
            else if (size == 2) {
                if (sign)
                    movsx(reg, word[address]);
                else
                    movzx(reg, word[address]);
            } else if (sign)
                movsx(reg, byte[address]);
            else
                movzx(reg, byte[address]);
            Write(r, reg);
        } else {
            if (r != 15) Read(reg, r);
            if (size == 4)
                mov(ptr[address], reg);
            else if (size == 2)
                mov(ptr[address], reg.cvt16());
            else
                mov(ptr[address], reg.cvt8());
        }
    }

    void TransferList(const Instruction& insn, unsigned offset) {
        const bool load = Bit(insn.word, 20);
        for (auto list = insn.word & 0xFFFF; list; offset += 4) {
            const unsigned r = std::countr_zero(list);
            list &= list - 1;
            if (r == 15 && !load) mov(edx, insn.pc_operand);
            Transfer(load, r, rcx + offset);
        }
    }

    void Multiple(const Instruction& insn, Cold& exit) {
        const unsigned w = insn.word, rn = Bits(w, 19, 16);
        const bool pre = Bit(w, 24), up = Bit(w, 23), load = Bit(w, 20);
        const unsigned size = 4 * std::popcount(w & 0xFFFF);
        Read(edx, rn);
        if (Bit(w, 21)) lea(r11d, ptr[rdx + (up ? int(size) : -int(size))]);
        if (up && pre) add(edx, 4);
        if (!up) sub(edx, pre ? size : size - 4);
        CheckPage(load, size, exit, edx);
        add(rcx, rdx);
        TransferList(insn, 0);
        if (Bit(w, 21)) Write(rn, r11d);
    }

    void TableBranch(const Instruction& insn, Cold& exit) {
        const unsigned w = insn.word, rn = Bits(w, 19, 16);
        const bool half = Bit(w, 20);
        Read(edx, w & 15);
        if (half) add(edx, edx);
        if (rn == 15)
            add(edx, insn.pc_operand);
        else if (Fixed(rn))
            add(edx, Guest(rn));
        else
            add(edx, Slot(rn));
        CheckPage(true, half ? 2 : 1, exit, edx);
        Transfer(true, 15, rcx + rdx, half ? 2 : 1);
        lea(edx, ptr[rdx * 2 + static_cast<std::int32_t>(insn.pc_operand | 1)]);
    }

    // One check for the entire span, including gaps and descending offsets.
    // Keep each original site: a failed check starts at the first instruction.
    unsigned Words(const Trace& trace, unsigned first, Cold& exit) {
        const auto* insns = &trace.instructions[first];
        const unsigned w = insns->word, rn = Bits(w, 19, 16);
        const bool load = Bit(w, 20);
        if (rn == 15) return 0;
        const auto offset = [](const Instruction& insn) { return Bit(insn.word, 23) ? int(insn.imm) : -int(insn.imm); };
        int low = offset(*insns), high = low;
        unsigned count = 0;
        for (; first + count < trace.count; ++count) {
            const auto& next = insns[count];
            if (!Word(next, rn, load)) break;
            const int disp = offset(next);
            constexpr int limit = AddressSpace::kPageSize - 4;
            if ((disp - low) % 4 || disp - low > limit || high - disp > limit) break;
            if (disp < low) low = disp;
            if (disp > high) high = disp;
        }
        if (count < 2) return 0;
        Read(edx, rn);
        if (low) add(edx, static_cast<unsigned>(low));
        CheckPage(load, high - low + 4, exit, edx);
        add(rcx, rdx);
        for (unsigned i = 0; i < count; ++i)
            Transfer(load, Bits(insns[i].word, 15, 12), rcx + (offset(insns[i]) - low));
        return count;
    }

    void Memory(const Instruction& insn, Cold& exit) {
        const unsigned w = insn.word, rn = Bits(w, 19, 16), rt = Bits(w, 15, 12);
        const bool dual = insn.cls == Class::Dual;
        const bool extra = dual || insn.cls == Class::SingleExtra;
        const bool pre = Bit(w, 24), up = Bit(w, 23), load = dual ? !Bit(w, 5) : Bit(w, 20);
        const bool wb = !pre || Bit(w, 21);
        const bool indexed = extra ? !Bit(w, 22) : Bit(w, 25);
        const auto displacement = static_cast<std::int32_t>(up ? insn.imm : 0U - insn.imm);
        if (indexed && !extra && pre && up && Fixed(rn) && Fixed(w & 15) && !Bits(w, 11, 9) && !Bits(w, 6, 5)) {
            lea(edx, ptr[Guest(rn).cvt64() + Guest(w & 15).cvt64() * (1 << Bits(w, 11, 7))]);
        } else if (!indexed && rn == 15) {
            mov(edx, (insn.pc_operand & ~3U) + displacement);
        } else if (!indexed && pre && Fixed(rn)) {
            if (displacement)
                lea(edx, ptr[Guest(rn).cvt64() + displacement]);
            else
                Read(edx, rn);
        } else {
            if (rn == 15)
                mov(edx, insn.pc_operand & ~3U);
            else
                Read(edx, rn);
            if (indexed) {
                Read(ecx, w & 15);
                if (!dual) Shift(ecx, extra ? 0 : Bits(w, 6, 5), extra ? Bits(w, 11, 8) : Bits(w, 11, 7));
                if (!pre) mov(r11d, edx);
                const auto moved = pre ? edx : r11d;
                if (up)
                    add(moved, ecx);
                else
                    sub(moved, ecx);
            } else if (!pre)
                lea(r11d, ptr[rdx + displacement]);
            else if (insn.imm)
                add(edx, static_cast<unsigned>(displacement));
        }
        if (pre && wb) mov(r11d, edx);
        const unsigned size = dual ? 8 : extra ? (Bits(w, 6, 5) == 2 ? 1 : 2) : Bit(w, 22) ? 1 : 4;
        CheckPage(load, size, exit, edx);
        if (dual) {
            add(rcx, rdx);
            Transfer(load, rt, rcx);
            Transfer(load, Bits(w, 11, 8), rcx + 4);
        } else if (!load && !Fixed(rt)) {
            add(rcx, rdx);  // EDX is needed for the store value
            Transfer(false, rt, rcx, size);
        } else {
            Transfer(load, rt, rcx + rdx, size, extra && Bit(w, 6));
        }
        if (wb) Write(rn, r11d);
    }

    bool NeonMemory(unsigned w, Cold& exit) {
        NeonTransfer t;
        if (!DecodeNeonTransfer(w, t)) return false;
        const bool load = Bit(w, 21);
        const unsigned rn = Bits(w, 19, 16), rm = w & 15, size = t.Size();
        Read(edx, rn);
        if (t.alignment > 1) {
            test(dl, t.alignment - 1);
            jnz(getCurr());
            exit.enter = Here() - 4;
        }
        if (size > t.alignment) {
            lea(ecx, ptr[rdx + size - 1]);
            xor_(ecx, edx);
            test(ecx, AddressSpace::kPageSize);
            jnz(getCurr());
            exit.check = Here() - 4;
        }
        CheckPage(load, 1, exit, edx);
        add(rcx, rdx);
        Structures(t, load);
        if (rm != 15) {
            if (rm == 13)
                add(edx, size);
            else if (Fixed(rm))
                add(edx, Guest(rm));
            else
                add(edx, Slot(rm));
            Write(rn, edx);
        }
        return true;
    }

    bool NeonCore(unsigned w) {
        const unsigned rt = Bits(w, 15, 12), d = Bits(w, 19, 16) + 16 * Bit(w, 7);
        if ((w >> 28) == 15 || (w & 0x0F000F1F) != 0x0E000B10 || rt == 15) return false;
        const bool load = Bit(w, 20), u = Bit(w, 23), b = Bit(w, 22), h = Bit(w, 5);
        Keep({});
        const auto core = Fixed(rt) ? Guest(rt) : edx;
        if (!load && u) {
            const bool q = Bit(w, 21);
            if (Bit(w, 6) || (b && h) || (q && (d & 1))) return false;
            const auto r = Temp(true);
            Read(core, rt);
            vmovd(r, core);
            Broadcast(r, r, b ? 8 : h ? 16 : 32);
            Commit(d, q, r);
        } else {
            if (!b && !h) return false;
            const auto r = Vector(d, false);
            const auto lane = static_cast<std::uint8_t>((4 * Bit(w, 21) + 2 * Bit(w, 6) + (b && h)) / (b ? 1 : 2));
            if (load) {
                if (b)
                    vpextrb(core, r, lane);
                else
                    vpextrw(core, r, lane);
                if (!u) {
                    if (b)
                        movsx(core, core.cvt8());
                    else
                        movsx(core, core.cvt16());
                }
                Write(rt, core);
            } else {
                Read(core, rt);
                if (b)
                    vpinsrb(r, r, core, lane);
                else
                    vpinsrw(r, r, core, lane);
                Commit(d, false, r);
            }
        }
        return true;
    }

    static bool ReferenceConversion(const VfpFields& f) {
        return f.op == VfpOp::FromHalf || f.op == VfpOp::ToHalf || f.op == VfpOp::FromFixed || f.op == VfpOp::ToFixed ||
               (f.op == VfpOp::ToInt && !f.option);
    }

    static bool NeedsScalar(VfpOp op) {
        return op != VfpOp::Move && op != VfpOp::Abs && op != VfpOp::Neg && op != VfpOp::Immediate;
    }

    void Prepare(Cold& exit, Mode needed) {
        if (mode == needed) return;
        const bool scalar = needed == Mode::Scalar;
        // Dominate both arms of a predicate. FZ fails before the predicate,
        // so ReferenceStep evaluates the original condition in that case.
        Forward ready;
        test(byte[rbx + FA_CTX_VFP_ACTIVE], scalar ? 1 : 2);
        Jump(Cc::NE, ready);
        call(Target(scalar ? stubs.vfp : stubs.neon));
        if (scalar) {
            jc(getCurr());
            exit.enter = Here() - 4;
        }
        Resolve(ready);
        flags_ready = compare_ready = false;
        mode = needed;
    }

    Address Constant(unsigned offset, bool wide = false) const {
        return ptr[rip + Target(stubs.constants + offset + (wide ? 8 : 0))];
    }

    void Compare(const VfpFields& f, bool forward) {
        const auto d = Bind(f.d, f.wide, true);
        const auto m = f.op == VfpOp::CompareZero ? xmm5 : Bind(f.m, f.wide, true);
        if (f.op == VfpOp::CompareZero) vxorps(xmm5, xmm5, xmm5);
        xor_(ecx, ecx);
        xor_(edx, edx);
        if (f.wide) {
            if (f.option)
                vcomisd(d, m);
            else
                vucomisd(d, m);
        } else {
            if (f.option)
                vcomiss(d, m);
            else
                vucomiss(d, m);
        }
        setc(cl);
        setz(dl);
        lea(ecx, ptr[rcx + rdx * 2]);
        lea(r11, Constant(offsetof(Constants, nzcv)));
        mov(edx, ptr[r11 + rcx * 4]);
        mov(ptr[rbx + FA_CTX_FPSCR_NZCV], edx);
        if (forward) {
            constexpr auto delta = offsetof(Constants, canonical) - offsetof(Constants, nzcv);
            movzx(eax, word[r11 + rcx * 2 + delta]);
            compare_ready = true;
        }
    }

    void VfpFlags() {
        mov(edx, ptr[rbx + FA_CTX_FPSCR_NZCV]);
        mov(eax, edx);
        shr(eax, 16);
        and_(eax, 0xC000);
        bt(edx, 29);
        setc(cl);
        or_(ah, cl);
        bt(edx, 28);
        setc(al);
    }

    // The guest detects tininess before rounding. At the boundary replay
    // the whole instruction, even if the rounded product is later added.
    // UCOMIS sets ZF on unordered too, without raising invalid for a qNaN.
    void CheckMinimum(Xmm value, bool wide, Xmm scratch) {
        vandps(scratch, value, Constant(offsetof(Constants, magnitude), wide));
        const auto minimum = Constant(offsetof(Constants, minimum), wide);
        if (wide)
            vucomisd(scratch, minimum);
        else
            vucomiss(scratch, minimum);
        je(getCurr());
    }

    void CheckNan(Xmm value, bool wide) {
        if (wide)
            vucomisd(value, value);
        else
            vucomiss(value, value);
        jp(getCurr());
    }

    void ToIntValue(const VfpFields& f, Xmm m, Cold& exit) {
        if (f.is_signed) {
            if (f.wide)
                vcvttsd2si(edx, m);
            else
                vcvttss2si(edx, m);
            cmp(edx, 0x80000000);
            je(getCurr());
        } else {
            // Saturation raises IOC instead of IXC. Never speculatively
            // truncate an out-of-range fraction, even into a 64-bit register.
            const auto lo = Constant(offsetof(Constants, lower), f.wide);
            const auto hi = Constant(offsetof(Constants, upper), f.wide);
            if (f.wide)
                vucomisd(m, lo);
            else
                vucomiss(m, lo);
            jbe(getCurr());  // includes unordered
            exit.check = Here() - 4;
            if (f.wide)
                vucomisd(m, hi);
            else
                vucomiss(m, hi);
            jae(getCurr());
        }
        exit.slow = Here() - 4;
        if (!f.is_signed) {
            if (f.wide)
                vcvttsd2si(rdx, m);
            else
                vcvttss2si(rdx, m);
        }
        const auto d = Bind(f.d, false, false);
        vmovd(d, edx);
        Store(f.d, false, d);
    }

    void VfpData(const VfpFields& f, Cold& exit) {
        using enum VfpOp;
        const bool wide = f.wide;
        if (f.op == Immediate) {
            const auto d = Bind(f.d, wide, false);
            mov(edx, f.immediate);
            vmovd(d, edx);
            if (wide) vpsllq(d, d, 32);
            Store(f.d, wide, d);
            return;
        }
        // Fold an uncached multiplier into the instruction instead of
        // displacing an accumulator or another live view.
        const bool multiply = f.op <= VfpOp::Nmul;
        const auto words = std::uint64_t{wide ? 3U : 1U} << f.m;
        const bool fold = multiply && f.n != f.m && f.d != f.m &&
                          std::none_of(views.begin(), views.end(), [words](View v) { return v.words == words; });
        const auto m = fold ? xmm5 : Bind(f.m, wide && f.op != FromInt, true);
        if (f.op == ToInt) return ToIntValue(f, m, exit);
        const auto n = f.op <= Div ? Bind(f.n, wide, true) : m;
        const bool acc = f.op <= Nmls;
        const bool out = f.op == ToDouble || (wide && f.op != ToSingle);
        const auto d = Bind(f.d, out, acc);
        const auto sign = Constant(offsetof(Constants, sign), wide);
        switch (f.op) {
        case Move:
            if (d != m) vmovaps(d, m);
            break;
        case Abs: vandps(d, m, Constant(offsetof(Constants, magnitude), wide)); break;
        case Neg: vxorps(d, m, sign); break;
        case FromInt:
            vmovd(edx, m);
            vxorps(d, d, d);
            if (wide) {
                if (f.is_signed)
                    vcvtsi2sd(d, d, edx);
                else
                    vcvtsi2sd(d, d, rdx);
            } else {
                if (f.is_signed)
                    vcvtsi2ss(d, d, edx);
                else
                    vcvtsi2ss(d, d, rdx);
            }
            break;
        case ToDouble: vcvtss2sd(d, m, m); break;
        case ToSingle: vcvtsd2ss(d, m, m); break;
        case Sqrt:
            if (wide)
                vsqrtsd(d, m, m);
            else
                vsqrtss(d, m, m);
            break;
        case Div:
            if (wide)
                vdivsd(d, n, m);
            else
                vdivss(d, n, m);
            break;
        case Add:
            if (wide)
                vaddsd(d, n, m);
            else
                vaddss(d, n, m);
            break;
        case Sub:
            if (wide)
                vsubsd(d, n, m);
            else
                vsubss(d, n, m);
            break;
        case Mul:
        case Nmul:
        case Mla:
        case Mls:
        case Nmla:
        case Nmls: {
            const auto product = acc ? xmm5 : d;
            const auto mem = File(f.m);
            const Operand& rhs = fold ? static_cast<const Operand&>(mem) : static_cast<const Operand&>(m);
            if (wide)
                vmulsd(product, n, rhs);
            else
                vmulss(product, n, rhs);
            if (acc) {
                // Two roundings. Check the product after its last use, so
                // the magnitude test can reuse XMM5 without evicting a view.
                if (f.op == Nmla) vxorps(d, d, sign);
                const auto left = f.op == Nmls ? product : d;
                const auto right = f.op == Nmls ? d : product;
                if (f.op == Mla) {
                    if (wide)
                        vaddsd(d, left, right);
                    else
                        vaddss(d, left, right);
                } else {
                    if (wide)
                        vsubsd(d, left, right);
                    else
                        vsubss(d, left, right);
                }
                CheckMinimum(product, wide, xmm5);
                exit.check = Here() - 4;
            }
            break;
        }
        default: throw std::logic_error("unexpected scalar VFP operation");
        }
        if (NeedsScalar(f.op) && f.op != FromInt) {
            if (f.op == Mul || f.op == Nmul || f.op == Div || f.op == ToSingle)
                CheckMinimum(d, out, xmm5);
            else
                CheckNan(d, out);
            exit.slow = Here() - 4;
            if (f.op == Nmul) vxorps(d, d, sign);
        }
        Store(f.d, out, d);
    }

    void MoveVfp(const Instruction& insn) {
        const unsigned w = insn.word;
        const bool pair = insn.cls == Class::VfpMovePair;
        const unsigned first = pair ? VfpWord(w & 15, Bit(w, 5), Bit(w, 8)) : VfpMoveWord(w);
        const bool load = Bit(w, 20);
        for (unsigned i = 0; i <= unsigned(pair); ++i) {
            const auto r = i ? Bits(w, 19, 16) : Bits(w, 15, 12);
            const auto reg = Bind(first + i, false, load);
            const auto core = Fixed(r) ? Guest(r) : edx;
            if (load) {
                vmovd(core, reg);
                Write(r, core);
            } else {
                Read(core, r);
                vmovd(reg, core);
                Store(first + i, false, reg);
            }
        }
    }

    void VfpTransfer(unsigned first, bool wide, bool load, const RegExp& address) {
        const auto reg = Bind(first, wide, !load);
        if (load) {
            if (wide)
                vmovsd(reg, ptr[address]);
            else
                vmovss(reg, ptr[address]);
            Store(first, wide, reg);
        } else if (wide)
            vmovsd(ptr[address], reg);
        else
            vmovss(ptr[address], reg);
    }

    unsigned VfpSingles(const Trace& trace, unsigned i, Cold& exit) {
        const auto* group = trace.instructions + i;
        const auto w = group->word, rn = Bits(w, 19, 16);
        const bool load = Bit(w, 20), wide = Bit(w, 8);
        const auto offset = [](const Instruction& insn) { return Bit(insn.word, 23) ? int(insn.imm) : -int(insn.imm); };
        int low = offset(*group), high = low;
        unsigned count = 1;
        if (rn != 15 && w >> 28 == 14 && !group->it_state) {
            for (; i + count < trace.count; ++count) {
                const auto& next = group[count];
                if (next.cls != Class::VfpSingle || next.it_state || next.word >> 28 != 14 ||
                    Bits(next.word, 19, 16) != rn || Bit(next.word, 20) != load || Bit(next.word, 8) != wide)
                    break;
                const int disp = offset(next);
                if (disp < low) low = disp;
                if (disp > high) high = disp;
            }
        }
        if (count == 1 && !low && !wide && Fixed(rn)) {
            const auto base = Guest(rn);
            CheckPage(load, 4, exit, base);
            VfpTransfer(VfpWord(Bits(w, 15, 12), Bit(w, 22), false), false, load, rcx + base.cvt64());
            return 1;
        }
        if (rn == 15)
            mov(edx, group->pc_operand + low);
        else if (low && Fixed(rn))
            lea(edx, ptr[Guest(rn).cvt64() + low]);
        else {
            Read(edx, rn);
            if (low) add(edx, static_cast<unsigned>(low));
        }
        CheckPage(load, high - low + (wide ? 8 : 4), exit, edx);
        if (count > 1) add(rcx, rdx);
        for (unsigned j = 0; j < count; ++j) {
            const auto op = group[j].word;
            const auto first = VfpWord(Bits(op, 15, 12), Bit(op, 22), wide);
            VfpTransfer(first, wide, load, count == 1 ? rcx + rdx : rcx + (offset(group[j]) - low));
        }
        return count;
    }

    void VfpList(unsigned w, unsigned offset, unsigned count) {
        const bool load = Bit(w, 20), wide = Bit(w, 8);
        const unsigned first = VfpWord(Bits(w, 15, 12), Bit(w, 22), wide);
        for (unsigned j = 0; j < count; j += wide ? 2 : 1)
            VfpTransfer(first + j, wide, load, rcx + (offset + j * 4));
    }

    void VfpMultiple(const Instruction& insn, Cold& exit) {
        const auto w = insn.word, rn = Bits(w, 19, 16);
        const bool load = Bit(w, 20), wide = Bit(w, 8), up = Bit(w, 23);
        const unsigned count = (w & 255) & ~unsigned(wide);
        if (rn == 15)
            mov(edx, insn.pc_operand);
        else
            Read(edx, rn);
        // Odd D lists adjust the base by one more word than they transfer.
        if (!up) sub(edx, insn.imm);
        CheckPage(load, count * 4, exit, edx);
        add(rcx, rdx);
        VfpList(w, 0, count);
        if (Bit(w, 21)) {
            if (up) add(edx, insn.imm);
            Write(rn, edx);
        }
    }

    void GroupMember(const Instruction& insn, unsigned offset) {
        const auto w = insn.word, rn = Bits(w, 19, 16), rt = Bits(w, 15, 12);
        const auto t = Describe(insn);
        bool writeback = Bit(w, 21);
        unsigned amount = insn.imm;
        switch (insn.cls) {
        case Class::VfpSingle: {
            const bool wide = Bit(w, 8);
            VfpTransfer(VfpWord(rt, Bit(w, 22), wide), wide, t.load, rcx + offset);
            return;
        }
        case Class::VfpMultiple: VfpList(w, offset, t.size / 4); break;
        case Class::Multiple:
            TransferList(insn, offset);
            amount = t.size;
            break;
        default:
            writeback |= !Bit(w, 24);
            if (insn.cls == Class::Dual) {
                Transfer(t.load, rt, rcx + offset);
                Transfer(t.load, Bits(w, 11, 8), rcx + (offset + 4));
            } else {
                Transfer(t.load, rt, rcx + offset, t.size, insn.cls == Class::SingleExtra && Bit(w, 6));
            }
            break;
        }
        // The decoder excludes loads that both overwrite and write back Rn.
        if (writeback && amount) {
            if (!Bit(w, 23)) amount = 0U - amount;
            if (Fixed(rn))
                add(Guest(rn), amount);
            else
                add(Slot(rn), amount);
        }
    }

    // For a local loop with uniform operand width throughout, keep up to
    // two live-ins in fixed slots. All paths that can drop these bindings
    // leave the trace. Three other slots suffice for a multiply-add.
    void LoopInputs(const Trace& trace) {
        std::uint64_t inputs = 0, written = 0;
        unsigned width = 0;
        for (unsigned i = 0; i < trace.count; ++i) {
            const auto& op = trace.instructions[i];
            if (op.cls < Class::NeonData && op.cls != Class::Slow && op.cls != Class::Helper &&
                op.cls != Class::Exclusive)
                continue;
            if (op.word >> 28 != 14 ||
                (op.cls != Class::VfpData && op.cls != Class::VfpSingle && op.cls != Class::VfpCompare))
                return;
            const bool wide = Bit(op.word, 8);
            width |= wide ? 2 : 1;
            if (width == 3) return;
            const auto bit = [](unsigned first) { return std::uint64_t{1} << first; };
            if (op.cls == Class::VfpSingle) {
                if (Bit(op.word, 20)) written |= bit(VfpWord(Bits(op.word, 15, 12), Bit(op.word, 22), wide));
                continue;
            }
            const auto f = DecodeVfpData(op.word);
            if (f.op > VfpOp::CompareZero) return;
            if (f.op <= VfpOp::Div) inputs |= bit(f.n) & ~written;
            if (f.op != VfpOp::Immediate && f.op != VfpOp::CompareZero) inputs |= bit(f.m) & ~written;
            if (f.op <= VfpOp::Nmls || op.cls == Class::VfpCompare) inputs |= bit(f.d) & ~written;
            if (op.cls == Class::VfpData) written |= bit(f.d);
        }
        while (inputs && pinned < 2) {
            const auto carried = inputs & written;
            const auto first = std::countr_zero(carried ? carried : inputs);
            Bind(first, width == 2, true);
            inputs &= ~(std::uint64_t{1} << first);
            ++pinned;
        }
    }

    void Generate(Block& output, const Trace& trace, std::span<const FlagRecipe> recipes, Stubs common, unsigned base) {
        // Only the separate stub assembler uses Xbyak labels. Start over here
        // even after an exception or a trial emission at the end of a region.
        setSize(0);
        block = &output;
        block->sites.clear();
        block->code.bytes = {};
        stubs = common;
        start = base;
        flags_ready = compare_ready = false;
        mode = Mode::Unknown;
        first_site = site_count = 0;
        views = {};
        age = pinned = busy = 0;
        literals.clear();
        literal_uses.clear();

        std::array<Cold, kMaxTraceInstructions> cold;
        Cold tail;
        Group group;

        const auto pc = trace.instructions[0].pc;
        const auto& last = trace.instructions[trace.count - 1];
        if (last.cls == Class::Branch && last.target == pc && last.word >> 28 < 14) LoopInputs(trace);
        const auto entry = static_cast<unsigned>(getSize());
        sub(r15, trace.count);
        js(getCurr());
        const unsigned budget = Here() - 4;
        for (unsigned i = 0; i < trace.count; ++i) {
            const auto& insn = trace.instructions[i];
            if (insn.cls == Class::Nop || insn.flow == Flow::KnownReturn) continue;
            const unsigned w = insn.word, cond = w >> 28, refund = trace.count - i - 1;
            auto& exit = cold[i];
            if (insn.cls == Class::Branch && cond < 14 && !Bit(w, 24) && !refund && insn.target == pc) {
                BackEdge(BranchCondition(cond), entry);
                continue;
            }
            NeonFields simd;
            if (insn.cls == Class::NeonData) {
                simd = DecodeNeon(w);
                if (NeedsNeon(simd.op)) Prepare(exit, Mode::Neon);
            }
            VfpFields fp;
            if (insn.cls == Class::VfpCompare || insn.cls == Class::VfpData) {
                fp = DecodeVfpData(w);
                if (!ReferenceConversion(fp) && NeedsScalar(fp.op)) Prepare(exit, Mode::Scalar);
            }
            Forward skip;
            const bool large = insn.cls == Class::NeonData || insn.cls == Class::NeonMemory ||
                               insn.cls == Class::Multiple || insn.cls == Class::VfpMultiple;
            if (cond < 14) Jump(BranchCondition(cond ^ 1), skip, large);
            flags_ready = compare_ready = false;
            switch (insn.cls) {
            case Class::Branch:
                if (Bit(w, 24) && !insn.dead_link) Immediate(14, insn.next);
                if (insn.flow != Flow::Follow) {
                    if (refund) add(r15, refund);
                    Link(exit, insn.target == pc);
                }
                break;
            case Class::CompareBranch:
                Read(edx, Bits(w, 19, 16));
                test(edx, edx);
                Jump(Bit(w, 20) ? Cc::E : Cc::NE, skip);
                if (refund) add(r15, refund);
                Link(exit, insn.target == pc);
                break;
            case Class::BranchRegister:
                Read(edx, w & 15);
                if (Bit(w, 5)) Immediate(14, insn.next);
                break;
            case Class::DataProcessing:
                Data(insn);
                if (insn.flow != Flow::Next && insn.Thumb()) or_(edx, 1);
                break;
            case Class::TableBranch:
                TableBranch(insn, exit);
                exit.resume = Here();
                break;
            case Class::Multiple:
            case Class::VfpMultiple:
            case Class::VfpSingle:
            case Class::Single:
            case Class::Dual:
            case Class::SingleExtra: {
                if (GroupAccess(group, trace, i, exit)) {
                    GroupMember(insn, group.offsets[i] - group.low);
                    break;
                }
                if (insn.cls == Class::VfpMultiple) {
                    VfpMultiple(insn, exit);
                    break;
                }
                const unsigned count = insn.cls == Class::VfpSingle ? VfpSingles(trace, i, exit)
                                       : insn.cls == Class::Single  ? Words(trace, i, exit)
                                                                    : 0;
                if (count) {
                    for (unsigned n = 0; n < count; ++n) {
                        cold[i + n].resume = Here();
                        cold[i + n].chain = n + 1 < count;
                        cold[i + n].redispatch = group.last > i + n;
                    }
                    i += count - 1;
                    break;
                }
                if (insn.cls == Class::Multiple)
                    Multiple(insn, exit);
                else
                    Memory(insn, exit);
                exit.resume = Here();
                break;
            }
            case Class::Multiply:
            case Class::MultiplyLong:
            case Class::HalfMultiply:
            case Class::HighMultiply: Multiply(insn); break;
            case Class::VfpMove:
            case Class::VfpMovePair: MoveVfp(insn); break;
            case Class::VfpFlags: VfpFlags(); break;
            case Class::VfpCompare: {
                const bool forward = cond == 14 && refund && trace.instructions[i + 1].cls == Class::VfpFlags &&
                                     trace.instructions[i + 1].word >> 28 == 14;
                Compare(fp, forward);
                if (forward) ++i;
                break;
            }
            case Class::VfpControl: {
                const auto rt = Bits(w, 15, 12);
                if (Bit(w, 20)) {
                    call(Target(stubs.vmrs));
                    Write(rt, edx);
                } else {
                    Read(edx, rt);
                    call(Target(stubs.vmsr));
                    jc(getCurr());
                    exit.slow = Here() - 4;
                }
                break;
            }
            case Class::VfpData:
                if (!ReferenceConversion(fp)) {
                    VfpData(fp, exit);
                    break;
                }
                [[fallthrough]];
            default:
                if (insn.cls == Class::NeonData && Neon(simd, exit.vector)) break;
                if (insn.cls == Class::NeonMemory && NeonMemory(w, exit)) break;
                if ((insn.cls == Class::NeonDuplicate || insn.cls == Class::Slow) && NeonCore(w)) break;
                if (WordExclusive(insn)) {
                    const bool load = Bit(w, 20);
                    Read(edx, Bits(w, 19, 16));
                    if (insn.imm) add(edx, insn.imm);
                    if (!load) Read(r11d, w & 15);
                    const auto stub = load ? stubs.ldrex : stubs.strex;
                    call(Target(stub));
                    jc(getCurr());
                    exit.slow = Here() - 4;
                    Write(Bits(w, 15, 12), edx);
                    // A hook can change the mapping. Redispatch by guest PC.
                    break;
                }
                if (!Reference(insn)) {
                    Other(insn);
                    break;
                }
                Forget();
                mode = Mode::Unknown;
                exit.unconditional = cond == 14 && !insn.it_state && !insn.it;
                if (i && cold[i - 1].unconditional && exit.unconditional)
                    cold[i - 1].chain = true;
                else {
                    jmp(getCurr(), T_NEAR);
                    exit.slow = Here() - 4;
                }
                exit.resume = Here();
                break;
            }
            // A hook can change the mapping, register file or FZ. Never
            // resume inside a live group, even after a register-only step.
            if (group.last > i) exit.redispatch = true;
            if (IsTransfer(insn.cls) && (mode != Mode::Unknown || age)) cold[i].redispatch = true;
            if (cond < 14 && (insn.cls >= Class::NeonData || insn.cls == Class::Slow)) Forget();
            if (insn.flow == Flow::Return) {
                cmp(edx, insn.target);
                jne(getCurr());
                exit.guard = Here() - 4;
                flags_ready = false;
            } else if (insn.flow == Flow::Indirect) {
                if (refund) add(r15, refund);
                Stub(stubs.indirect);
            }
            if (cond < 14 || insn.cls == Class::CompareBranch) Resolve(skip);
            if (cond < 14) flags_ready = compare_ready = false;
        }
        if (trace.fall_through) Link(tail, trace.resume_pc == pc);
        // A flushed product can raise IXC on x86 but only UFC on ARM.
        // Restore the pre-instruction flags before the ordinary slow exit.
        for (unsigned i = 0; i < trace.count; ++i) {
            auto& exit = cold[i];
            if (!exit.vector.rollback) continue;
            Resolve(exit.vector.fail);
            vldmxcsr(ptr[rbx + FA_CTX_HOST_FPSR]);
            jmp(getCurr(), T_NEAR);
            exit.slow = Here() - 4;
        }
        first_site = Here();
        site_count = 1 + (tail.patch != 0);
        for (unsigned i = 0; i < trace.count; ++i)
            site_count += (cold[i].patch != 0) + cold[i].HasSlowSite() + (cold[i].guard != 0);
        block->sites.reserve(site_count);
        Resolve(budget);
        Leave({Exit::Budget, 0, pc, trace.count});
        const auto emit_link = [&](Cold& exit, unsigned target) {
            if (!exit.patch) return;
            Resolve(exit.patch);
            Site link{Exit::Link, 0, target, 0};
            link.patch = exit.patch;
            Leave(link);
        };
        emit_link(tail, trace.resume_pc);
        for (unsigned i = 0; i < trace.count; ++i) {
            auto& exit = cold[i];
            const auto& insn = trace.instructions[i];
            emit_link(exit, insn.target);
            // A compare or integer conversion may need a recipe only
            // when it is the first user of the floating-point environment.
            if (!exit.HasSlowSite() && insn.flow != Flow::Return) {
                if (insn.stale_flags) recipes = recipes.subspan(1);
                continue;
            }
            Site site{exit.chain ? Exit::SlowNext : Exit::Slow, 0, exit.redispatch ? 0U : exit.resume, trace.count - i,
                      insn};
            if (insn.stale_flags) {
                site.recipe = recipes.front();
                recipes = recipes.subspan(1);
            }
            if (exit.HasSlowSite()) {
                if (exit.retry) {
                    site.exit = Exit::Retry;
                    site.resume = pc;
                }
                if (exit.vector.fail.count && !exit.vector.rollback) Resolve(exit.vector.fail);
                Resolve(exit.enter);
                Resolve(exit.check);
                Resolve(exit.slow);
                Leave(site);
            }
            if (insn.flow == Flow::Return) {
                Resolve(exit.guard);
                site.exit = Exit::Guard;
                --site.refund;  // the return retired, unlike a failed load
                Leave(site);
            }
        }
        Literals();
        Finish(block->code);
    }

    static bool WordExclusive(const Instruction& insn) {
        return insn.cls == Class::Exclusive && !Bits(insn.word, 22, 21);
    }

    static bool Reference(const Instruction& insn) {
        const auto cls = insn.cls;
        return cls == Class::Slow || cls == Class::Helper || (cls == Class::Exclusive && !WordExclusive(insn)) ||
               (cls >= Class::NeonData && cls <= Class::NeonMemory) ||
               (cls == Class::VfpData && ReferenceConversion(DecodeVfpData(insn.word)));
    }
};

}  // namespace

void SynchronizeInstructions() {
#ifdef _MSC_VER
    int regs[4];
    __cpuid(regs, 0);
#else
    unsigned a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0) : "memory");
#endif
}

void Analyze(Trace& trace, std::vector<FlagRecipe>& recipes) {
    // Even a register-only reference step can lose its continuation on invalidation.
    std::array<Class, kMaxTraceInstructions> original;
    for (unsigned i = 0; i < trace.count; ++i) {
        auto& cls = trace.instructions[i].cls;
        original[i] = cls;
        // Like VLDR these have no core writes, are not pure for LR
        // elimination, and can expose the pre-instruction NZCV on exit.
        if (Emitter::Reference(trace.instructions[i])) cls = Class::Slow;
        else if (cls == Class::VfpCompare ||
                 (cls == Class::VfpData && Emitter::NeedsScalar(DecodeVfpData(trace.instructions[i].word).op)))
            cls = Class::VfpSingle;
    }
    FindDeadLinks(trace);
    recipes.clear();
    AnalyzeFlags(trace, &recipes,
                 [](void* p) -> FlagRecipe& { return static_cast<std::vector<FlagRecipe>*>(p)->emplace_back(); });
    for (unsigned i = 0; i < trace.count; ++i)
        trace.instructions[i].cls = original[i];
}

struct CodeBuffer::Storage {
    Scratch scratch;
    Emitter emitter{scratch};
};

CodeBuffer::CodeBuffer() : storage(std::make_unique_for_overwrite<Storage>()) {}

CodeBuffer::~CodeBuffer() = default;

Stubs EmitStubs(CodeBuffer& code) {
    CheckCpu();
    Assembler a(code.storage->scratch);
    auto stubs = a.Common();
    a.Finish(code);
    return stubs;
}

void Emit(Block& block, const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start) {
    block.code.storage->emitter.Generate(block, trace, recipes, stubs, start);
}

}  // namespace fastarm::jit
