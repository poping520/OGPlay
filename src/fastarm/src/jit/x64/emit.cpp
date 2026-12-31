#include "code.h"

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

void CheckCpu() {
    const auto extended = Cpuid(0).a >= 7 ? Cpuid(7).b : 0U;
    const auto amd = Cpuid(0x80000000).a >= 0x80000001 ? Cpuid(0x80000001).c : 0U;
    std::string missing;
    if (!Bit(extended, 5)) missing += " AVX2";
    if (!Bit(extended, 3)) missing += " BMI1";
    if (!Bit(extended, 8)) missing += " BMI2";
    if (!Bit(amd, 5)) missing += " LZCNT";
    if (!missing.empty()) throw std::runtime_error("FastArm JIT missing CPU features:" + missing);
}

// Xbyak writes into caller storage, never into executable memory.
using Scratch = std::array<std::byte, kMaxTraceBytes>;

struct Assembler : CodeGenerator {
    explicit Assembler(Scratch& scratch) : CodeGenerator(scratch.size(), scratch.data()) {}

    void Finish(CodeBuffer& code) {
        nop((0U - getSize()) % kCodeAlignment);
        ready();
        const auto* begin = getCode<const std::byte*>();
        code.bytes.assign(begin, begin + getSize());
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
        return stubs;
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
    unsigned alignment = 0, slow = 0, guard = 0;
    unsigned resume = 0, patch = 0;
    bool unconditional = false, chain = false;

    // Chained members need no branch. Exclusive calls need no continuation.
    bool HasSlowSite() const { return slow || resume; }
};

struct Emitter : Assembler {
    Emitter(Scratch& scratch, Block& output, Stubs common, unsigned base)
        : Assembler(scratch), block(output), stubs(common), start(base) {}

    Block& block;
    Stubs stubs;
    unsigned start;
    bool flags_ready = false;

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
        const auto index = static_cast<unsigned>(block.sites.size());
        site.offset = first_site + index * kSiteBytes;
        block.sites.push_back(site);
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
    void Branch(unsigned cond, Label& target, LabelType distance = T_AUTO) {
        if (!flags_ready) {
            if (ConditionReads(cond) & kFlagV) cmp(al, 0x81);
            if (cond != 6 && cond != 7) sahf();
        }
        switch (cond) {
        case 0: je(target, distance); break;
        case 1: jne(target, distance); break;
        case 2: jc(target, distance); break;
        case 3: jnc(target, distance); break;
        case 4: js(target, distance); break;
        case 5: jns(target, distance); break;
        case 6: jo(target, distance); break;
        case 7: jno(target, distance); break;
        case 8:
            cmc();
            ja(target, distance);
            break;
        case 9:
            cmc();
            jbe(target, distance);
            break;
        case 10: jge(target, distance); break;
        case 11: jl(target, distance); break;
        case 12: jg(target, distance); break;
        case 13: jle(target, distance); break;
        }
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
        Label done, small;
        test(ecx, ecx);
        jz(done);  // zero preserves both the operand and the original carry
        if (f.shift_type == 3) {
            ror(r11d, cl);
            if (carry) bt(r11d, 31);  // nonzero multiples of 32 too
        } else {
            cmp(ecx, 32);
            jb(small);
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
            jmp(done);
            L(small);
            if (f.shift_type == 0)
                shl(r11d, cl);
            else if (f.shift_type == 1)
                shr(r11d, cl);
            else
                sar(r11d, cl);
        }
        if (carry) setc(ah);
        L(done);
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
        Label done;
        jno(done);
        or_(dword[rbx + FA_CTX_NZCV], 1U << 27);
        L(done);
    }

    void Saturate(unsigned w) {
        const bool u = Bit(w, 22);
        const unsigned bits = Bits(w, 20, 16);
        Shift(edx, Bit(w, 6) ? 2 : 0, Bits(w, 11, 7));
        if (!u && bits == 31) return;
        const unsigned high = (1U << bits) - 1;
        const unsigned low = u ? 0 : ~high;
        Label done;
        mov(ecx, edx);
        if (low) sub(ecx, low);
        cmp(ecx, high - low);
        jbe(done);
        mov(ecx, low);
        test(edx, edx);
        mov(edx, high);
        cmovs(edx, ecx);
        or_(dword[rbx + FA_CTX_NZCV], 1U << 27);
        L(done);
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

    // EDX is the wrapped guest address. R11D may hold pending writeback.
    // The page bias in RCX can be used directly with RDX for a single transfer.
    void CheckPage(bool load, unsigned size, Cold& exit) {
        if (size > 4) {
            mov(ecx, edx);
            and_(ecx, AddressSpace::kPageSize - 1);
            add(ecx, size - 4);
            test(ecx, ~(AddressSpace::kPageSize - 4U));
            jnz(getCurr());
            exit.alignment = Here() - 4;
        } else if (size > 1) {
            test(dl, size - 1);
            jnz(getCurr());
            exit.alignment = Here() - 4;
        }
        mov(ecx, edx);
        shr(ecx, AddressSpace::kPageBits);
        mov(rcx, ptr[(load ? r12 : r13) + rcx * 8]);
        test(rcx, rcx);
        jz(getCurr());
        exit.slow = Here() - 4;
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

    void Multiple(const Instruction& insn, Cold& exit) {
        const unsigned w = insn.word, rn = Bits(w, 19, 16);
        const bool pre = Bit(w, 24), up = Bit(w, 23), load = Bit(w, 20);
        unsigned list = w & 0xFFFF;
        const unsigned size = 4 * std::popcount(list);
        Read(edx, rn);
        if (Bit(w, 21)) lea(r11d, ptr[rdx + (up ? int(size) : -int(size))]);
        if (up && pre) add(edx, 4);
        if (!up) sub(edx, pre ? size : size - 4);
        CheckPage(load, size, exit);
        add(rcx, rdx);
        for (unsigned offset = 0; list; offset += 4) {
            const unsigned r = std::countr_zero(list);
            list &= list - 1;
            if (r == 15 && !load) mov(edx, insn.pc_operand);
            Transfer(load, r, rcx + offset);
        }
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
        CheckPage(true, half ? 2 : 1, exit);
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
            const auto op = next.word;
            if (next.cls != Class::Single || next.flow != Flow::Next || next.it_state || next.it || op >> 28 != 14 ||
                Bit(op, 25) || !Bit(op, 24) || Bit(op, 22) || Bit(op, 21) || Bit(op, 20) != load ||
                Bits(op, 19, 16) != rn || (load && Bits(op, 15, 12) == rn))
                break;
            const int disp = offset(next);
            constexpr int limit = AddressSpace::kPageSize - 4;
            if ((disp - low) % 4 || disp - low > limit || high - disp > limit) break;
            if (disp < low) low = disp;
            if (disp > high) high = disp;
        }
        if (count < 2) return 0;
        Read(edx, rn);
        if (low) add(edx, static_cast<unsigned>(low));
        CheckPage(load, high - low + 4, exit);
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
        CheckPage(load, size, exit);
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

    void Generate(const Trace& trace, std::span<const FlagRecipe> recipes) {
        std::array<Cold, kMaxTraceInstructions> cold;
        Cold tail;

        const auto pc = trace.instructions[0].pc;
        Label entry;
        const auto& last = trace.instructions[trace.count - 1];
        if (last.cls == Class::Branch && last.target == pc && last.word >> 28 < 14) L(entry);
        sub(r15, trace.count);
        js(getCurr());
        const unsigned budget = Here() - 4;
        for (unsigned i = 0; i < trace.count; ++i) {
            const auto& insn = trace.instructions[i];
            if (insn.cls == Class::Nop || insn.flow == Flow::KnownReturn) continue;
            const unsigned w = insn.word, cond = w >> 28, refund = trace.count - i - 1;
            auto& exit = cold[i];
            if (insn.cls == Class::Branch && cond < 14 && !Bit(w, 24) && !refund && insn.target == pc) {
                Branch(cond, entry);
                continue;
            }
            Label skip;
            if (cond < 14) Branch(cond ^ 1, skip, insn.cls == Class::Multiple ? T_NEAR : T_AUTO);
            flags_ready = false;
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
                if (Bit(w, 20))
                    jz(skip);
                else
                    jnz(skip);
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
            case Class::Multiple:
                Multiple(insn, exit);
                exit.resume = Here();
                break;
            case Class::TableBranch:
                TableBranch(insn, exit);
                exit.resume = Here();
                break;
            case Class::Single:
                if (const auto count = Words(trace, i, exit)) {
                    for (unsigned n = 0; n < count; ++n) {
                        cold[i + n].resume = Here();
                        cold[i + n].chain = n + 1 < count;
                    }
                    i += count - 1;
                    break;
                }
                [[fallthrough]];
            case Class::Dual:
            case Class::SingleExtra:
                Memory(insn, exit);
                exit.resume = Here();
                break;
            case Class::Multiply:
            case Class::MultiplyLong:
            case Class::HalfMultiply:
            case Class::HighMultiply: Multiply(insn); break;
            default:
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
            if (insn.flow == Flow::Return) {
                cmp(edx, insn.target);
                jne(getCurr());
                exit.guard = Here() - 4;
                flags_ready = false;
            } else if (insn.flow == Flow::Indirect) {
                if (refund) add(r15, refund);
                Stub(stubs.indirect);
            }
            if (cond < 14 || insn.cls == Class::CompareBranch) L(skip);
            if (cond < 14) flags_ready = false;
        }
        if (trace.fall_through) Link(tail, trace.resume_pc == pc);
        first_site = Here();
        site_count = 1 + (tail.patch != 0);
        for (unsigned i = 0; i < trace.count; ++i)
            site_count += (cold[i].patch != 0) + cold[i].HasSlowSite() + (cold[i].guard != 0);
        block.sites.reserve(site_count);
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
            if (!exit.HasSlowSite() && insn.flow != Flow::Return) continue;
            Site site{exit.chain ? Exit::SlowNext : Exit::Slow, 0, exit.resume, trace.count - i, insn};
            if (insn.stale_flags) {
                site.recipe = recipes.front();
                recipes = recipes.subspan(1);
            }
            if (exit.HasSlowSite()) {
                Resolve(exit.alignment);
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
        Finish(block.code);
    }

    static bool WordExclusive(const Instruction& insn) {
        return insn.cls == Class::Exclusive && !Bits(insn.word, 22, 21);
    }

    static bool Reference(const Instruction& insn) {
        const auto cls = insn.cls;
        return cls == Class::Slow || cls == Class::Helper || (cls == Class::Exclusive && !WordExclusive(insn)) ||
               cls >= Class::NeonData;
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

std::vector<FlagRecipe> Analyze(Trace& trace) {
    // Even a register-only reference step can lose its continuation on invalidation.
    std::array<Class, kMaxTraceInstructions> original;
    for (unsigned i = 0; i < trace.count; ++i) {
        auto& cls = trace.instructions[i].cls;
        original[i] = cls;
        if (Emitter::Reference(trace.instructions[i])) cls = Class::Slow;
    }
    FindDeadLinks(trace);
    std::vector<FlagRecipe> recipes;
    AnalyzeFlags(trace, &recipes,
                 [](void* p) -> FlagRecipe& { return static_cast<std::vector<FlagRecipe>*>(p)->emplace_back(); });
    for (unsigned i = 0; i < trace.count; ++i)
        trace.instructions[i].cls = original[i];
    return recipes;
}

Stubs EmitStubs(CodeBuffer& code) {
    CheckCpu();
    Scratch scratch;
    Assembler a(scratch);
    auto stubs = a.Common();
    a.Finish(code);
    return stubs;
}

Block Emit(const Trace& trace, std::span<const FlagRecipe> recipes, Stubs stubs, std::uint32_t start) {
    Scratch scratch;
    Block block;
    Emitter a(scratch, block, stubs, start);
    a.Generate(trace, recipes);
    return block;
}

}  // namespace fastarm::jit
