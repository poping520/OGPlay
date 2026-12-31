// Opt-in check of the reference interpreter against Dynarmic, the only independent implementation at hand.
// Built only when FASTARM_DYNARMIC_BUILD names an OGPlay build tree that already contains Dynarmic.

#include "fastarm/cpu.h"
#include "../page_buffer.h"
#include "random_program.h"
#include "neon.h"
#include "vfp.h"

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace fastarm;
using fastarm::test::kCodeBase;
using fastarm::test::kDataBase;
using fastarm::test::kDataSize;

namespace {

constexpr std::uint32_t kCodeSize = 0x4000;

struct Oracle final : Dynarmic::A32::UserCallbacks {
    template <typename T>
    T Read(std::uint32_t address) {
        T value{};
        if (address - kDataBase <= kDataSize - sizeof(T)) {
            std::memcpy(&value, data.data() + (address - kDataBase), sizeof(T));
        } else if (address - kCodeBase <= kCodeSize - sizeof(T)) {
            std::memcpy(&value, code.data() + (address - kCodeBase), sizeof(T));
        }
        return value;
    }

    template <typename T>
    void Write(std::uint32_t address, T value) {
        if (address - kDataBase <= kDataSize - sizeof(T)) {
            std::memcpy(data.data() + (address - kDataBase), &value, sizeof(T));
        }
    }

    std::uint8_t MemoryRead8(std::uint32_t a) override { return Read<std::uint8_t>(a); }

    std::uint16_t MemoryRead16(std::uint32_t a) override { return Read<std::uint16_t>(a); }

    std::uint32_t MemoryRead32(std::uint32_t a) override { return Read<std::uint32_t>(a); }

    std::uint64_t MemoryRead64(std::uint32_t a) override { return Read<std::uint64_t>(a); }

    void MemoryWrite8(std::uint32_t a, std::uint8_t v) override { Write(a, v); }

    void MemoryWrite16(std::uint32_t a, std::uint16_t v) override { Write(a, v); }

    void MemoryWrite32(std::uint32_t a, std::uint32_t v) override { Write(a, v); }

    void MemoryWrite64(std::uint32_t a, std::uint64_t v) override { Write(a, v); }

    void InterpreterFallback(std::uint32_t, std::size_t) override {
        refused = true;
        Stop();
    }

    void CallSVC(std::uint32_t) override { Stop(); }

    // The kind is not usable: the arm64 backend of Dynarmic passes garbage. Hints do not end up here by default.
    void ExceptionRaised(std::uint32_t, Dynarmic::A32::Exception) override {
        refused = true;
        Stop();
    }

    void AddTicks(std::uint64_t used) override { ticks = used > ticks ? 0 : ticks - used; }

    std::uint64_t GetTicksRemaining() override { return ticks; }

    void Stop() {
        stopped = true;
        jit->HaltExecution();
    }

    std::vector<std::uint8_t> code = std::vector<std::uint8_t>(kCodeSize);
    std::vector<std::uint8_t> data = std::vector<std::uint8_t>(kDataSize);
    std::uint64_t ticks = 0;
    bool stopped = false;
    bool refused = false;
    Dynarmic::A32::Jit* jit = nullptr;
};

std::string Hex(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%08x", value);
    return buffer;
}

void Report(const std::string& message) {
    std::fputs((message + "\n").c_str(), stdout);
    std::fflush(stdout);
}

bool IsVfp(std::uint32_t word, bool thumb) {
    return (word & 0x0C000E00) == 0x0C000A00 && (word >> 24 & 3) != 3 &&
           (thumb ? word >> 28 == 0xE : word >> 28 != 0xF);
}

}  // namespace

int main(int argc, char** argv) {
    const std::uint64_t programs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20000;
    auto code_pages = AllocatePages(kCodeSize);
    auto data_pages = AllocatePages(kDataSize);
    auto* code = code_pages.get();
    auto* data = data_pages.get();
    AddressSpace memory;
    if (!memory.Map(GuestAddress{kCodeBase}, code, kCodeSize, Permission::Read | Permission::Execute) ||
        !memory.Map(GuestAddress{kDataBase}, data, kDataSize, Permission::Read | Permission::Write)) {
        return 1;
    }
    Cpu cpu(memory, nullptr, {.backend = Backend::Reference});
    Oracle oracle;
    Dynarmic::A32::UserConfig config;
    config.callbacks = &oracle;
    Dynarmic::A32::Jit jit(config);
    oracle.jit = &jit;

    const auto start = [&](const test::Program& program, std::uint64_t seed) {
        std::memset(code, 0, kCodeSize);
        std::memcpy(code, program.code.data(), program.code.size() * 2);
        for (std::uint32_t i = 0; i < kDataSize; ++i)
            data[i] = static_cast<std::uint8_t>(i * 7 + seed);
        std::memcpy(oracle.code.data(), code, kCodeSize);
        std::memcpy(oracle.data.data(), data, kDataSize);
        cpu.InvalidateCode(GuestAddress{kCodeBase}, kCodeSize);
        cpu.State().regs = program.registers;
        cpu.State().cpsr = program.cpsr;
        cpu.Vfp().regs = program.vfp;
        cpu.Vfp().fpscr = program.fpscr;
        jit.ClearCache();
        jit.ExtRegs() = program.vfp;
        jit.SetFpscr(program.fpscr);
        jit.Regs() = program.registers;
        jit.SetCpsr(program.cpsr);
        oracle.ticks = 200000;
        oracle.stopped = false;
        oracle.refused = false;
    };
    const auto same_state = [&](std::uint32_t fpscr_mask = 0xF7F7009F) {
        const auto& expected = jit.Regs();
        const auto& actual = cpu.State().regs;
        return std::equal(actual.begin(), actual.end(), expected.begin()) &&
               ((jit.Cpsr() ^ cpu.State().cpsr) & 0xFE0FFC20) == 0 &&  // NZCVQ, GE, IT, T
               jit.ExtRegs() == cpu.Vfp().regs && ((jit.Fpscr() ^ cpu.Vfp().fpscr) & fpscr_mask) == 0 &&
               std::memcmp(oracle.data.data(), data, kDataSize) == 0;
    };
    // ARM DDI 0406C A2.7. The x64 backend accumulates MXCSR status, which
    // differs from ARM exceptions even with matching results. Never relax a
    // register, mode, QC, memory or control-flow comparison. See MODULE.md.
#if defined(_M_X64) || defined(__x86_64__)
    constexpr bool x64 = true;
#else
    constexpr bool x64 = false;
#endif
    unsigned integer_ixc = 0, vfp_flags = 0, neon_flags = 0;
    const auto known_flags = [&](std::uint32_t word, bool neon) {
        if (!x64) return false;
        const auto dyn = jit.Fpscr(), ref = cpu.Vfp().fpscr;
        const auto extra = dyn & ~ref & 0x9F, missing = ref & ~dyn & 0x9F;
        if (!(extra | missing)) return false;
        const auto lanes = neon ? DecodeNeon(word) : NeonFields{};
        const auto vector = lanes.op;
        if (neon && vector < NeonOp::FAdd) return false;
        if (!neon && (word & 0x0F000E10) != 0x0E000A00) return false;
        const auto vfp = neon ? VfpFields{} : DecodeVfpData(word);
        const auto scalar = vfp.op;
        const bool convert = neon ? vector == NeonOp::ToFixed : scalar == VfpOp::ToFixed || scalar == VfpOp::ToInt;
        const bool flush = neon || (ref & (1U << 24));
        // DAZ loses IDC. FTZ sets IXC as well as UFC when it flushes a result.
        unsigned lost = flush ? 0x80 : 0;
        unsigned added = flush && (ref & 8) ? 0x10 : 0;
        // ARM tests tininess before rounding. SSE can miss UFC when a tiny
        // product or conversion rounds to the minimum normal, including inside a MAC.
        const auto& regs = cpu.Vfp().regs;
        if (!neon && !flush && (ref & 0x10)) {
            const bool mac = scalar >= VfpOp::Mla && scalar <= VfpOp::Nmls;
            const bool multiply = scalar == VfpOp::Mul || scalar == VfpOp::Nmul;
            const bool minimum = vfp.wide && multiply ? (regs[vfp.d + 1] & 0x7FFFFFFF) == 0x00100000 && !regs[vfp.d]
                                                      : (regs[vfp.d] & 0x7FFFFFFF) == 0x00800000;
            if (mac || (minimum && (multiply || scalar == VfpOp::ToSingle))) lost |= 8;
        }
        if (convert) {
            // Clamping before conversion loses IOC or IXC. Scaling to fixed
            // point can raise OFC and IXC instead of the saturation exception.
            lost |= 0x11;
            if (ref & 1) added |= 0x10;
            if ((ref & 1) && (neon || scalar == VfpOp::ToFixed)) added |= 4;
        }
        // SSE min/max signals invalid for quiet NaNs too.
        if (vector >= NeonOp::FMax && vector <= NeonOp::FPMin) {
            for (unsigned i = 0; i < lanes.count; ++i)
                if (regs[2 * lanes.d + i] == 0x7FC00000) added |= 1;
        }
        if ((extra & ~added) || (missing & ~lost) || !same_state(0xFFF7009F & ~(extra | missing))) return false;
        ++(neon ? neon_flags : vfp_flags);
        // Keep a known exception discrepancy from propagating through a later VMRS.
        jit.SetFpscr(ref);
        return true;
    };
    const auto report_state = [&] {
        Report("  cpsr " + Hex(jit.Cpsr()) + " / " + Hex(cpu.State().cpsr));
        for (unsigned i = 0; i < 16; ++i) {
            if (jit.Regs()[i] != cpu.State().regs[i])
                Report("  r" + std::to_string(i) + " " + Hex(jit.Regs()[i]) + " / " + Hex(cpu.State().regs[i]));
        }
        Report("  fpscr " + Hex(jit.Fpscr()) + " / " + Hex(cpu.Vfp().fpscr));
        for (unsigned i = 0; i < 64; ++i) {
            if (jit.ExtRegs()[i] != cpu.Vfp().regs[i])
                Report("  s" + std::to_string(i) + " " + Hex(jit.ExtRegs()[i]) + " / " + Hex(cpu.Vfp().regs[i]));
        }
    };

    int mismatches = 0;
    for (const int mode : {0, 1, 2, 3}) {
        const bool thumb = (mode & 1) != 0;
        const bool vfp = mode >= 2;
        std::uint64_t compared = 0;
        std::uint64_t instructions = 0;
        std::uint64_t unpredictable = 0;
        for (std::uint64_t seed = 1; seed <= programs && mismatches < 5; ++seed) {
            const test::Program program = test::MakeProgram(seed, thumb, vfp);
            start(program, seed);
            if (vfp) {
                // In step all the way: Dynarmic does not follow a change of the rounding mode through linked blocks.
                ++compared;
                for (int step = 0; step < 300; ++step) {
                    const std::uint32_t pc = cpu.State().regs[15];
                    const std::uint32_t before = cpu.Vfp().fpscr;
                    if (cpu.Run(1).reason != StopReason::BudgetExhausted) break;
                    std::uint32_t raw = 0;
                    std::memcpy(&raw, code + (pc - kCodeBase), 4);
                    if (thumb) raw = raw << 16 | raw >> 16;
                    // A VMSR can enable short vectors even in a scalar test program.
                    // VCVTB/T remain scalar. Prevent Dynarmic from repeating them.
                    const auto length = before & kFpscrLength;
                    const bool scalar_half = length && IsVfp(raw, thumb) && (raw & 0x0FBE0F50) == 0x0EB20A40;
                    if (scalar_half) jit.SetFpscr(before & ~kFpscrLength);
                    (void)jit.Step();
                    if (scalar_half) jit.SetFpscr(jit.Fpscr() | length);
                    if (oracle.refused) {
                        // Short vectors are unpredictable for some registers, and two values of Stride always are.
                        if (!IsVfp(raw, thumb) || (before & 0x00370000) != 0) break;
                        ++mismatches;
                        Report("MISMATCH " + Hex(raw) + " is executed, but refused by Dynarmic, fpscr before " +
                               Hex(before));
                        break;
                    }
                    ++instructions;
                    // Dynarmic converts to 16-bit fixed point by way of 32 bits, with other exceptions.
                    if ((raw & 0x0FBE0ED0) == 0x0EBE0A40) jit.SetFpscr(cpu.Vfp().fpscr);
                    if (thumb && (raw & 0xFFFFF0FF) == 0xF3EF8000) {  // MRS, see RandomThumbProgram
                        jit.Regs()[raw >> 8 & 15] = cpu.State().regs[raw >> 8 & 15];
                    }
                    if (same_state()) continue;
                    if (IsVfp(raw, thumb) && known_flags(raw, false)) continue;
                    ++mismatches;
                    Report("MISMATCH seed " + std::to_string(seed) + " step " + std::to_string(step) + " at " +
                           Hex(pc) + ", next word " + Hex(raw) + ", fpscr before " + Hex(before));
                    report_state();
                    break;
                }
                unpredictable += oracle.refused ? 1 : 0;
                continue;
            }
            const RunResult result = cpu.Run(100000);
            if (result.reason != StopReason::SupervisorCall) continue;
            while (!oracle.stopped && oracle.ticks > 0)
                jit.Run();
            if (oracle.refused) {  // an unpredictable instruction, see below
                ++unpredictable;
                continue;
            }
            ++compared;
            instructions += result.executed;
            if (oracle.stopped && same_state()) continue;
            // Even an integer branch to an SVC can set IXC during block lookup under guest MXCSR.
            if (x64 && oracle.stopped && jit.Fpscr() == 0x10 && cpu.Vfp().fpscr == 0 && same_state(0xF7F7008F)) {
                ++integer_ixc;
                continue;
            }
            ++mismatches;
            Report("MISMATCH seed " + std::to_string(seed));
            start(program, seed);
            for (std::uint64_t step = 0; step < result.executed; ++step) {  // find the first difference
                const std::uint32_t pc = cpu.State().regs[15];
                const std::uint32_t cpsr = cpu.State().cpsr;
                (void)cpu.Run(1);
                (void)jit.Step();
                if (same_state()) continue;
                std::uint32_t raw = 0;
                std::memcpy(&raw, code + (pc - kCodeBase), 4);
                Report("  instruction " + std::to_string(step) + " at " + Hex(pc) + ", next word " + Hex(raw) +
                       ", cpsr before " + Hex(cpsr));
                for (std::uint32_t i = 0; i < kDataSize; ++i) {
                    if (data[i] != oracle.data[i]) {
                        Report("  memory at " + Hex(kDataBase + i));
                        break;
                    }
                }
                break;
            }
            report_state();
        }
        Report(std::string(thumb ? "thumb" : "a32") + (vfp ? " vfp" : "") + ": compared " + std::to_string(compared) +
               " of " + std::to_string(programs) + " programs (" + std::to_string(unpredictable) + " unpredictable), " +
               std::to_string(instructions) + " instructions, " + std::to_string(mismatches) + " mismatches");
        if (compared == 0) ++mismatches;
    }

    // One Thumb instruction at a time: every 16-bit encoding, then random 32-bit ones. Where exactly one side refuses the
    // instruction, its form is only listed: Dynarmic also refuses what the architecture leaves unpredictable.
    std::map<std::string, std::uint64_t> refused;
    std::uint64_t accepted = 0;
    const std::uint64_t singles = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 200000;
    for (std::uint64_t i = 0; i < 0x10000 + singles && mismatches < 5; ++i) {
        test::Random random(i + 1);
        std::uint32_t raw = static_cast<std::uint32_t>(i);
        const bool wide = i >= 0xE800;
        if (wide) raw = (0xE800 + random.Below(0x1600)) << 16 | (random.Next() & 0xFFFF);
        test::Program program;
        if (wide) program.code.push_back(static_cast<std::uint16_t>(raw >> 16));
        program.code.push_back(static_cast<std::uint16_t>(raw));
        for (int k = 0; k < 4; ++k)
            program.code.push_back(0xDF00);
        for (std::uint32_t& value : program.registers)
            value = random.Below(2) == 0 ? kDataBase + 0x1000 + 4 * random.Below(0x1000) : InterestingValue(random);
        for (const unsigned r : {0U, 13U})
            program.registers[r] = kDataBase + 0x1000 + 4 * random.Below(0x1000);
        program.registers[15] = kCodeBase;
        program.cpsr = (random.Next() & 0xF80F0000) | 0x30;
        if (random.Below(4) == 0) program.cpsr |= random.Below(14) << 12 | 0x800;  // last one of an IT block
        start(program, i);
        const RunResult result = cpu.Run(1);
        if (wide && (raw & 0xFFFFF0FF) == 0xF3EF8000) continue;  // MRS, see RandomThumbProgram
        // Outside of the subset: coprocessor, VFP, NEON, and exclusive accesses, which crash Dynarmic without a monitor.
        if (wide && ((raw & 0xEC000000) == 0xEC000000 || (raw & 0xFF100000) == 0xF9000000 ||
                     (raw & 0xFFE00000) == 0xE8400000 || ((raw & 0xFFE00000) == 0xE8C00000 && (raw & 0xF0) >= 0x20))) {
            continue;
        }
        if (result.reason == StopReason::MemoryFault || result.reason == StopReason::Breakpoint ||
            (wide && (raw & 0xF800D000) == 0xF000C000 && (raw & 1) != 0)) {
            continue;
        }
        const bool unsupported = result.reason == StopReason::UnsupportedInstruction;
        const bool supervisor = result.reason == StopReason::SupervisorCall;
        jit.Step();
        if (unsupported || oracle.refused) {
            if (unsupported != oracle.refused && (program.cpsr & 0xFC00) == 0) {
                const std::uint32_t form = wide ? raw >> 20 : raw >> 8;
                ++refused[(unsupported ? "fastarm refuses " : "dynarmic refuses ") + Hex(form)];
            }
            continue;
        }
        if ((cpu.State().cpsr & 0x20) == 0 && (cpu.State().regs[15] & 2) != 0) continue;  // misaligned A32 target
        ++accepted;
        if (supervisor || same_state()) continue;
        ++mismatches;
        Report("MISMATCH instruction " + Hex(raw) + " cpsr before " + Hex(program.cpsr));
        report_state();
    }
    Report("single thumb instructions: " + std::to_string(accepted) + " compared, " + std::to_string(mismatches) +
           " mismatches");

    // VFP instructions of random bits, for the encodings that must be refused: executing one that Dynarmic refuses is a
    // mismatch, and refusing must leave everything as it was.
    std::uint64_t executed = 0;
    std::uint64_t rejected = 0;
    for (std::uint64_t i = 0; i < 2 * singles && mismatches < 5; ++i) {
        test::Random random(i + 1);
        const bool thumb = (i & 1) != 0;
        std::uint32_t raw = 0xEC000A00 | (random.Next() & 0x03FFF1FF);
        if (random.Below(2) == 0) raw = (raw & ~0x01000010U) | 0x02B00040;  // more of the forms with one operand
        if (random.Below(2) == 0) raw |= 0x02000000;
        if ((raw & 0x03000000) == 0x03000000) raw &= ~0x01000000U;
        test::Program program;
        program.code = {static_cast<std::uint16_t>(thumb ? raw >> 16 : raw),
                        static_cast<std::uint16_t>(thumb ? raw : raw >> 16)};
        for (std::uint32_t& value : program.registers)
            value = kDataBase + 0x1000 + 4 * random.Below(0x1000);
        program.registers[15] = kCodeBase;
        for (std::uint32_t& value : program.vfp)
            value = random.Below(2) == 0 ? InterestingValue(random) : random.Next();
        program.fpscr = random.Next() & 0xF7C0009F;
        program.cpsr = (random.Next() & 0xF80F0000) | (thumb ? 0x30 : 0x10);
        if (thumb && random.Below(4) == 0) program.cpsr |= 0xE800;  // last one of an IT block, always
        start(program, i);
        const StopReason reason = cpu.Run(1).reason;
        (void)jit.Step();
        const bool unsupported = reason == StopReason::UnsupportedInstruction;
        if (unsupported != oracle.refused) {
            ++refused[std::string(thumb ? "thumb" : "a32") +
                      (unsupported ? " vfp, fastarm refuses " : " vfp, dynarmic refuses ") + Hex(raw & 0xFFFF0FF0)];
        }
        if (unsupported) {
            ++rejected;
            if (cpu.State().regs == program.registers && cpu.State().cpsr == program.cpsr &&
                cpu.Vfp().regs == program.vfp && cpu.Vfp().fpscr == program.fpscr) {
                continue;
            }
        } else if (!oracle.refused) {
            ++executed;
            if ((raw & 0x0FBE0ED0) == 0x0EBE0A40) jit.SetFpscr(cpu.Vfp().fpscr);  // as above
            if (reason == StopReason::MemoryFault || same_state()) continue;
            if (known_flags(raw, false)) continue;
        }
        ++mismatches;
        Report("MISMATCH vfp instruction " + Hex(raw) + (thumb ? " thumb" : " a32") +
               (unsupported      ? ", refused but not without effect"
                : oracle.refused ? ", refused by Dynarmic"
                                 : "") +
               ", fpscr before " + Hex(program.fpscr));
        if (!unsupported && !oracle.refused) report_state();
    }
    Report("single vfp instructions: " + std::to_string(executed) + " compared, " + std::to_string(rejected) +
           " refused, " + std::to_string(mismatches) + " mismatches");
    executed = rejected = 0;
    std::uint64_t excluded = 0;
    for (std::uint64_t i = 0; i < singles && mismatches < 5; ++i) {
        test::Random random(i + 311);
        const bool thumb = i & 1;
        auto word = 0xF2000000 | (random.Next() & 0x1FFFFFF);
        const bool transfer = random.Below(6) == 0;
        if (transfer) word = 0xF4000000 | (random.Next() & 0xEFFFFF);
        const auto raw = !thumb     ? word
                         : transfer ? (word & 0xFFFFFF) | 0xF9000000
                                    : ((word & 0xFFFFFF) | 0xEF000000 | ((word & 0x1000000) << 4));
        test::Program program;
        program.code = {std::uint16_t(thumb ? raw >> 16 : raw), std::uint16_t(thumb ? raw : raw >> 16)};
        for (auto& r : program.registers)
            r = kDataBase + 0x1000 + 32 * random.Below(64);
        program.registers[15] = kCodeBase;
        program.cpsr = thumb ? 0x30 : 0x10;
        for (auto& v : program.vfp)
            v = random.Below(3) ? random.Next() : InterestingValue(random);
        program.fpscr = random.Next() & 0xF7C00000;
        start(program, i);
        const auto result = cpu.Run(1);
        // Random invalid ASIMD encodings can hit a translator assertion in Dynarmic. The
        // independent direction here checks accepted instructions. Negative cases live in fastarm_tests.
        if (result.reason == StopReason::UnsupportedInstruction) {
            ++rejected;
            if (cpu.State().regs != program.registers || cpu.State().cpsr != program.cpsr ||
                cpu.Vfp().regs != program.vfp || cpu.Vfp().fpscr != program.fpscr || result.executed != 0 ||
                std::memcmp(oracle.data.data(), data, kDataSize) != 0) {
                ++mismatches;
                Report("effect on rejected NEON " + Hex(raw));
            }
            continue;
        }
        // The pinned translator lacks VQRSHL, refuses 64-bit VQADD/VQSUB and implements
        // VRECPS/VRSQRTS with the fused A64 step instead of AArch32's two roundings.
        if ((word & 0xFE800F10) == 0xF2000510 || (word & 0xFEB00D10) == 0xF2300010 ||
            (word & 0xFF900F10) == 0xF2000F10) {
            ++excluded;
            continue;
        }
        jit.Step();
        // D-form estimate on Dynarmic also divides by zero in the two unused lanes.
        const bool estimate = (word & 0xFFBF0F50) == 0xF3BB0500;
        const bool extra_dzc = estimate && (jit.Fpscr() & 2) && !(cpu.Vfp().fpscr & 2);
        if (!oracle.refused && result.reason == StopReason::BudgetExhausted &&
            (same_state(extra_dzc ? 0xFFF7009D : 0xFFF7009F) || (!transfer && known_flags(word, true)))) {
            ++executed;
            continue;
        }
        ++mismatches;
        Report("MISMATCH neon " + Hex(raw) + (oracle.refused ? " dyn refused" : "") + " before " + Hex(program.fpscr));
        if (!oracle.refused) report_state();
    }
    Report("single NEON instructions: " + std::to_string(executed) + " compared, " + std::to_string(rejected) +
           " refused, " + std::to_string(excluded) + " outside oracle, " + std::to_string(mismatches) + " mismatches");
    if (x64)
        Report("Dynarmic x64 FPSCR differences: integer IXC " + std::to_string(integer_ixc) + ", VFP " +
               std::to_string(vfp_flags) + ", NEON " + std::to_string(neon_flags));
    if (argc > 3) {
        for (const auto& [form, count] : refused)
            Report("  " + form + " x" + std::to_string(count));
    }
    return mismatches == 0 ? 0 : 1;
}
