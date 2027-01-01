#include "fastarm/code_memory.h"
#include "../page_buffer.h"
#include "random_neon.h"
#include "random_program.h"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace fastarm::test {
namespace {

void Report(const std::string& message) {
    std::fputs((message + "\n").c_str(), stdout);
    std::fflush(stdout);
}

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template <std::size_t CodeWords = 1024>
struct Image {
    PageArena arena;
    AddressSpace memory;
    using Code = std::array<std::uint32_t, CodeWords>;
    using Data = std::array<std::uint32_t, kDataSize / 4>;
    Code& code = *std::construct_at(reinterpret_cast<Code*>(arena.Allocate(GuestAddress{kCodeBase}, sizeof(Code))));
    Data& data = *std::construct_at(reinterpret_cast<Data*>(arena.Allocate(GuestAddress{kDataBase}, sizeof(Data))));

    Image() {
        memory.SetDirectBase(arena.Base());
        Check(memory.Map(GuestAddress{kCodeBase}, code.data(), sizeof(code), Permission::Read | Permission::Execute),
              "code map");
        Check(memory.Map(GuestAddress{kDataBase}, data.data(), sizeof(data), Permission::Read | Permission::Write),
              "data map");
    }
};

bool Same(const RunResult& a, const RunResult& b) {
    return a.reason == b.reason && a.executed == b.executed && a.fault_address == b.fault_address &&
           a.fault_access == b.fault_access && a.svc_immediate == b.svc_immediate && a.instruction == b.instruction;
}

bool Same(const VfpState& a, const VfpState& b) {
    return a.regs == b.regs && a.fpscr == b.fpscr;
}

void ReportVfp(std::ostringstream& text, const VfpState& a, const VfpState& b) {
    text << std::hex << " fpscr " << a.fpscr << "/" << b.fpscr;
    for (unsigned i = 0; i < a.regs.size(); ++i)
        if (a.regs[i] != b.regs[i])
            text << " word " << std::dec << i << std::hex << " " << a.regs[i] << "/" << b.regs[i];
}

void Differential(bool vfp) {
    Image a, b;
    auto code = AllocateCode(1 << 20);
    JitCache cache(b.memory, *code);
    JitCpu jit(cache);
    Cpu reference(a.memory, nullptr, {.backend = Backend::Reference});
    unsigned faults = 0;
    constexpr unsigned programs = 2000;
    for (bool thumb : {false, true}) {
        for (unsigned seed = 1; seed <= programs; ++seed) {
            const auto program = MakeProgram(seed, thumb, vfp);
            Random random(seed);
            for (auto& word : a.data)
                word = random.Next();
            b.data = a.data;
            a.code.fill(0);
            Check(program.code.size() * 2 <= sizeof(a.code), "program size");
            std::memcpy(a.code.data(), program.code.data(), program.code.size() * 2);
            b.code = a.code;
            jit.InvalidateCode(GuestAddress{kCodeBase}, sizeof(b.code));
            jit.State() = reference.State() = {program.registers, program.cpsr};
            jit.Vfp() = reference.Vfp() = {program.vfp, program.fpscr};
            // As in the interpreter differential, bound execution even if guest control flow loops forever.
            for (unsigned part = 0; part < 40; ++part) {
                const auto budget = part % 10 == 9  ? 10000
                                    : part % 3 == 0 ? 1 + random.Below(16)
                                                    : 65 + random.Below(256);
                const auto pc = jit.State().regs[15];
                const auto expected = reference.Run(budget);
                const auto result = jit.Run(budget);
                if (!Same(expected, result) || reference.State().regs != jit.State().regs ||
                    reference.State().cpsr != jit.State().cpsr || !Same(reference.Vfp(), jit.Vfp()) ||
                    a.data != b.data) {
                    std::ostringstream text;
                    text << (thumb ? "Thumb" : "A32") << " seed " << seed << " part " << part << " budget " << budget
                         << " retired " << expected.executed << "/" << result.executed << std::hex << " pc " << pc
                         << " cpsr " << reference.State().cpsr << "/" << jit.State().cpsr << '\n';
                    for (int i = 0; i < 16; ++i)
                        if (reference.State().regs[i] != jit.State().regs[i])
                            text << "r" << std::dec << i << std::hex << " " << reference.State().regs[i] << "/"
                                 << jit.State().regs[i] << '\n';
                    ReportVfp(text, reference.Vfp(), jit.Vfp());
                    Report(text.str());
                    throw std::runtime_error("JIT differential mismatch");
                }
                if (result.reason == StopReason::MemoryFault) ++faults;
                if (result.reason != StopReason::BudgetExhausted) break;
            }
        }
    }
    Check(faults && jit.Stats().translated_instructions && jit.Stats().translated_bytes && jit.Stats().link_exits,
          "missing differential coverage");
    Report((vfp ? "VFP " : "") + std::to_string(programs) + " A32 + " + std::to_string(programs) + " Thumb programs, " +
           std::to_string(faults) + " memory faults, 0 differences");
}

// A random instruction followed immediately by SVC makes even a dead result or flag observable.
// Keep the rest of the slot filled with traps for branches into the padding.
std::uint32_t MakeSlot(std::mt19937& random, bool thumb, std::uint32_t* slot) {
    std::uint32_t word = random();
    const unsigned kind = random() % 8;
    if (!thumb) {
        if (random() % 4) word = (word & 0x0FFFFFFF) | 0xE0000000;
        if (kind < 4)
            word &= ~0x0C000000U;
        else if (kind < 7)
            word = (word & ~0x0C000000U) | 0x04000000;
        if (kind == 0) word &= ~0xF80U;                          // LSR 32, ASR 32, RRX
        if (kind == 1) word = (word & 0xF000002F) | 0x012FFF10;  // BX, BLX
        slot[0] = word;
        slot[1] = slot[2] = slot[3] = 0xEF000000;
        return word;
    }
    std::array<std::uint16_t, 8> halves;
    halves.fill(0xDF00);
    halves[0] = static_cast<std::uint16_t>(word);
    if (kind < 4) halves[0] = 0xE800 | (word & 0x17FF);
    if (kind == 7) halves[0] = 0x4700 | (word & 0xF8);
    const bool wide = halves[0] >= 0xE800;
    if (wide) halves[1] = word >> 16;
    std::memcpy(slot, halves.data(), sizeof(halves));
    return wide ? (std::uint32_t{halves[0]} << 16) | halves[1] : halves[0];
}

std::uint32_t Operand(std::mt19937& random) {
    const auto kind = random() % 8;
    if (kind < 4) return kDataBase + (random() % kDataSize & (kind < 3 ? ~3U : ~0U));
    if (kind == 4) return random() % 70;
    if (kind == 5) return 0x80000000U >> (random() % 32);
    return random();
}

void SingleInstructions(unsigned rounds, unsigned first_seed) {
    constexpr unsigned integer_slots = 1024, slots = integer_slots + 512;
    Image<slots * 4> a, b;
    auto code = AllocateCode(4 << 20);
    JitCache cache(b.memory, *code);
    JitCpu jit(cache);
    Cpu reference(a.memory, nullptr, {.backend = Backend::Reference});
    for (unsigned round = 0; round < rounds; ++round) {
        std::mt19937 random(first_seed + round);
        const bool thumb = round & 1;
        std::array<std::uint32_t, slots> raw;
        Random fp(first_seed + round);
        for (unsigned i = 0; i < integer_slots; ++i)
            raw[i] = MakeSlot(random, thumb, &a.code[4 * i]);
        for (unsigned i = integer_slots; i < slots; ++i) {
            const auto w = RandomVfp(fp, 9, false);
            raw[i] = w;
            a.code[4 * i] = thumb ? (w << 16 | w >> 16) : w;
            std::fill_n(&a.code[4 * i + 1], 3, thumb ? 0xDF00DF00U : 0xEF000000U);
        }
        b.code = a.code;
        jit.InvalidateCode(GuestAddress{kCodeBase}, sizeof(b.code));
        for (unsigned i = 0; i < slots; ++i) {
            for (unsigned rep = 0; rep < 3; ++rep) {
                CpuState state;
                for (auto& reg : state.regs)
                    reg = Operand(random);
                state.regs[15] = kCodeBase + 16 * i;
                state.cpsr = (random() & 0xF80F0000) | (thumb ? 0x30 : 0x10);
                state.thread_pointer = 0xCAFE1234;
                if (i >= integer_slots) {
                    state.regs[9] = kDataBase + (fp.Below(kDataSize) & ~3U);
                    reference.Vfp() =
                        jit.Vfp() = {RandomVfpRegisters(fp), RandomFpscr(fp, false) | (fp.Next() & 0xF0000000)};
                }
                reference.State() = jit.State() = state;
                for (unsigned j = 0; j < 8; ++j) {
                    const auto at = random() % a.data.size();
                    a.data[at] = b.data[at] = random();
                }
                const auto expected = reference.Run(100);
                const auto result = jit.Run(100);
                if (Same(expected, result) && reference.State().regs == jit.State().regs &&
                    reference.State().cpsr == jit.State().cpsr && Same(reference.Vfp(), jit.Vfp()) && a.data == b.data)
                    continue;
                std::ostringstream text;
                text << (thumb ? "Thumb" : "A32") << " seed " << first_seed + round << " slot " << i << " rep " << rep
                     << " retired " << expected.executed << "/" << result.executed << std::hex << " raw " << raw[i]
                     << " cpsr " << state.cpsr << " -> " << reference.State().cpsr << "/" << jit.State().cpsr;
                for (unsigned g = 0; g < 16; ++g)
                    if (reference.State().regs[g] != jit.State().regs[g])
                        text << " r" << std::dec << g << std::hex << " " << state.regs[g] << " -> "
                             << reference.State().regs[g] << "/" << jit.State().regs[g];
                ReportVfp(text, reference.Vfp(), jit.Vfp());
                Report(text.str());
                throw std::runtime_error("single-instruction mismatch");
            }
        }
    }
    Report(std::to_string(3ULL * slots * rounds) + " single-instruction runs, 0 differences");
}

#if defined(_M_X64) || defined(__x86_64__)
constexpr bool kX64 = true;

std::uint64_t Fpcr() {
    return _mm_getcsr() & ~0x3FU;
}

std::uint64_t Fpsr() {
    return _mm_getcsr() & 0x3FU;
}
#else
constexpr bool kX64 = false;
std::uint64_t Fpcr() {
    std::uint64_t value;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value));
    return value;
}

std::uint64_t Fpsr() {
    std::uint64_t value;
    __asm__ volatile("mrs %0, fpsr" : "=r"(value));
    return value;
}
#endif

void FloatingEnvironment() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);

    struct Hooks final : Host {
        JitCpu* cpu = nullptr;
        const std::uint64_t control = Fpcr(), status = Fpsr();

        bool ReadMemory(GuestAddress, std::uint32_t, std::uint32_t& value) override {
            Check(Fpcr() == control && Fpsr() == status, "host environment in memory hook");
            Check(cpu->Vfp().fpscr == 0x20800002, "VCMP and division flags in memory hook");
            cpu->Vfp().fpscr = 0x01000000;  // flush inputs to zero
            cpu->Vfp().regs[12] = 0x3F800000;
            cpu->Vfp().regs[2] = 1;
            value = 42;
            return true;
        }

        SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t imm) override {
            Check(Fpcr() == control && Fpsr() == status, "host environment in SVC");
            if (!imm) return SupervisorAction::Stop;
            Check(cpu->Vfp().fpscr == 0x01000080 && cpu->Vfp().regs[6] == 0 && cpu->Vfp().regs[16] == 0x40000000,
                  "memory hook mode change");
            cpu->Vfp().fpscr = 0;
            return SupervisorAction::Continue;
        }
    } hooks;

    JitCpu cpu(cache, &hooks);
    hooks.cpu = &cpu;
    image.code = {0xEE810A02,              // vdiv s0, s2, s4
                  0xEEB50A40,              // vcmp s0, #0
                  0xE5940000,              // ldr r0, [r4] (hook)
                  0xF2068D46,              // vadd q4,q3,q3 after the hook enabled FZ
                  0xEE313A02,              // vadd s6, s2, s4
                  0xEF000001, 0xEE314A02,  // vadd s8, s2, s4
                  0xEF000000};
    cpu.State().regs[15] = kCodeBase;
    cpu.Vfp().regs[2] = 0x3F800000;
    cpu.Vfp().fpscr = 0x00800000;
    const auto result = cpu.Run(100);
    Check(result.reason == StopReason::SupervisorCall && result.executed == 8 && cpu.State().regs[0] == 42 &&
              cpu.Vfp().regs[8] == 1 && cpu.Vfp().fpscr == 0 && cpu.Stats().slow_executions == (kX64 ? 4 : 3),
          "SVC mode change");
    Check(Fpcr() == hooks.control && Fpsr() == hooks.status, "host environment after Run");
}

// Register-only VFP conversions have no Host hook. Invalidate just the conversion on
// another thread until the JIT demonstrably redispatches between it and the fault.
void ConversionFaultFlags() {
    Image image;
    auto code = AllocateCode(1 << 20);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    for (auto conversion : {0xEEB20A41U, 0xEEB30A41U, 0xEEBA0AC0U, 0xEEBE0AC0U, 0xEEBD0A41U}) {
        image.code = {0xE3500001,  // cmp r0, #1: C and V set
                      conversion,
                      0xE5941000,  // ldr r1, [r4]: fault, flags normally recovered from the CMP
                      0xE3500000,  // cmp r0, #0: kills the first CMP on success
                      0xEF000000};
        cache.InvalidateCode(GuestAddress{kCodeBase}, sizeof(image.code));
        const auto invalidate = [&] { cache.InvalidateCode(GuestAddress{kCodeBase + 4}, 4); };
        std::atomic<bool> done{false};
        std::thread writer([&] {
            while (!done.load(std::memory_order_relaxed))
                invalidate();
        });
        bool redispatched = false, correct = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            invalidate();
            auto& s = cpu.State();
            s = {};
            s.regs[0] = 0x80000000;
            s.regs[15] = kCodeBase;
            s.cpsr = 0xC8000010;
            const auto before = cpu.Stats().traces;
            const auto result = cpu.Run(10);
            correct = result.reason == StopReason::MemoryFault && result.executed == 2 &&
                      result.instruction == image.code[2] && s.regs[15] == kCodeBase + 8 && s.cpsr == 0x38000010;
            // The original trace contains the LDR. Only a rejected continuation translates
            // a second trace starting at that LDR. A normal fault alone cannot pass the test.
            redispatched = cpu.Stats().traces == before + 2;
        } while (correct && !redispatched && std::chrono::steady_clock::now() < deadline);
        done.store(true, std::memory_order_relaxed);
        writer.join();
        Check(correct, "lost CPSR at fault after VFP conversion");
        Check(redispatched, "no VFP conversion invalidation before fault");
    }
}

// Exercise both sides of the x64 result checks with known bit patterns.
// The SVC is the only unconditional reference step.
void ScalarVfp() {
    Image image;
    auto code = AllocateCode(1 << 20);
    JitCache cache(image.memory, *code);
    JitCpu jit(cache);
    Cpu ref(image.memory, nullptr, {.backend = Backend::Reference});
    const auto run = [&](VfpState fp, bool replay, unsigned retired = 3) {
        CpuState state{};
        state.regs[15] = kCodeBase;
        state.cpsr = 0xC8000010;
        ref.State() = jit.State() = state;
        ref.Vfp() = jit.Vfp() = fp;
        const auto before = jit.Stats().slow_executions;
        const auto control = Fpcr(), status = Fpsr();
        const auto a = ref.Run(32), b = jit.Run(32);
        Check(Same(a, b) && b.executed == retired && b.reason == StopReason::SupervisorCall &&
                  ref.State().regs == jit.State().regs && ref.State().cpsr == jit.State().cpsr &&
                  Same(ref.Vfp(), jit.Vfp()) && Fpcr() == control && Fpsr() == status,
              "scalar VFP result and environment");
        Check(jit.Stats().slow_executions == before + 1 + (kX64 && replay), "scalar VFP execution path");
    };
    const auto program = [&](unsigned word) {
        image.code = {word, 0xEEF13A10, 0xEF000000};  // VMRS r3, FPSCR
        cache.InvalidateCode(GuestAddress{kCodeBase}, 4);
    };
    const auto put = [](VfpState& fp, unsigned at, std::uint64_t value) {
        fp.regs[at] = static_cast<unsigned>(value);
        fp.regs[at + 1] = static_cast<unsigned>(value >> 32);
    };
    for (unsigned word : {0xEE210A02U, 0xEE010A02U, 0xEE810A02U, 0xEE210B02U, 0xEE010B02U, 0xEE810B02U, 0xEEB70BC2U}) {
        program(word);
        const bool narrow = word == 0xEEB70BC2, wide = word & 0x100;
        const bool divide = (word & 0x00F00000) == 0x00800000;
        for (unsigned sign : {0U, 1U}) {
            // Just below the normal boundary, but already normal if
            // rounded to the destination precision with unbounded exponent.
            if (!divide) {
                VfpState edge{};
                const auto negative = std::uint64_t{sign} << (wide ? 63 : 31);
                if (narrow) {
                    put(edge, 4, negative | 0x380FFFFFFFFFFFFFULL);
                } else {
                    put(edge, 2, negative | (wide ? 0x0010000000000001ULL : 0x00800001U));
                    put(edge, 4, wide ? 0x3FEFFFFFFFFFFFFEULL : 0x3F7FFFFEU);
                }
                run(edge, true);
                const bool out64 = wide && !narrow;
                const auto minimum =
                    (std::uint64_t{sign} << (out64 ? 63 : 31)) | (out64 ? 0x0010000000000000ULL : 0x00800000U);
                const auto& result = jit.Vfp();
                Check(result.regs[0] == static_cast<unsigned>(minimum) && (!out64 || result.regs[1] == minimum >> 32) &&
                          result.fpscr == 0x18 && jit.State().regs[3] == 0x18,
                      "rounding up to the smallest normal loses UFC");
            }
            for (unsigned mode = 0; mode < 4; ++mode) {
                VfpState fp{};
                fp.fpscr = mode << 22;
                const auto negative = std::uint64_t{sign} << (wide ? 63 : 31);
                if (narrow) {
                    put(fp, 4, negative | 0x380FFFFFE0000000ULL);
                } else {
                    put(fp, 2, negative | (wide ? 0x001FFFFFFFFFFFFFULL : 0x00FFFFFFU));
                    put(fp, 4,
                        wide ? (divide ? 0x4000000000000000ULL : 0x3FE0000000000000ULL)
                             : (divide ? 0x40000000U : 0x3F000000U));
                    if ((word & 0x00F00000) == 0) put(fp, 0, wide ? 0x3FF0000000000000ULL : 0x3F800000U);
                }
                run(fp, mode == 0 || mode == 1 + sign);
                Check(jit.Vfp().fpscr == (fp.fpscr | 0x18) && jit.State().regs[3] == jit.Vfp().fpscr,
                      "tininess before rounding: UFC and IXC");
            }
        }
    }
    for (unsigned dn : {0U, 1U << 25}) {
        VfpState fp{};
        fp.fpscr = dn;
        program(0xEE310A02);  // VADD s0,s2,s4
        fp.regs[2] = 0x7FC01234;
        fp.regs[4] = 0xFF801234;
        run(fp, true);
        Check(jit.Vfp().regs[0] == (dn ? 0x7FC00000 : 0xFFC01234), "signalling NaN priority");
        fp.regs[2] = 0x7F800000;
        fp.regs[4] = 0xFF800000;
        run(fp, true);
        Check(jit.Vfp().regs[0] == 0x7FC00000, "positive default NaN");
    }
    program(0xEEBC0BC2);  // VCVT.U32.F64 s0,d2
    for (double input : {-0.5, -1.5, 4294967295.5, 4294967296.5}) {
        VfpState fp{};
        put(fp, 4, std::bit_cast<std::uint64_t>(input));
        const bool invalid = input <= -1 || input >= 4294967296.0;
        run(fp, invalid);
        Check(jit.Vfp().fpscr == (invalid ? 1U : 16U), "unsigned invalid versus inexact");
    }
    for (unsigned compare : {0xEEB40A41U, 0xEEB40AC1U}) {
        for (unsigned cond = 0; cond < 14; ++cond) {
            image.code = {compare, 0xEEF1FA10, (cond << 28) | 0x03A01001, 0xEF000000};
            cache.InvalidateCode(GuestAddress{kCodeBase}, 16);
            for (unsigned arg : {0xBF800000U, 0U, 0x3F800000U, 0x7FC00001U, 0xFF800001U}) {
                VfpState fp{};
                fp.regs[0] = arg;
                run(fp, false, 4);
            }
        }
    }
    image.code = {0xEE810A02,  // vdiv s0,s2,s4
                  0xEEF13A10,  // vmrs r3,fpscr
                  0xEEE10A10,  // vmsr fpscr,r0 (clear exceptions)
                  0xEEF14A10,  // vmrs r4,fpscr
                  0xEF000000};
    cache.InvalidateCode(GuestAddress{kCodeBase}, 20);
    VfpState div{};
    div.regs[2] = 0x3F800000;
    div.fpscr = 0x68000010;
    run(div, false, 5);
    Check(jit.State().regs[3] == 0x68000012 && jit.State().regs[4] == 0 && jit.Vfp().fpscr == 0,
          "VMRS merges and VMSR clears active exceptions");

    if (kX64) {
        // The second CMP kills the first on success. NaN forces a new
        // trace starting at the faulting LDR, with no recipe for that CMP.
        image.code = {0xE3500001, 0xEE310A02, 0xE5941000, 0xE3500000, 0xEF000000};
        cache.InvalidateCode(GuestAddress{kCodeBase}, 20);
        jit.State() = {};
        jit.State().regs[15] = kCodeBase;
        jit.State().regs[0] = 0x80000000;
        jit.State().cpsr = 0xC8000010;
        jit.Vfp() = {};
        jit.Vfp().regs[2] = 0x7FC00123;
        const auto before = jit.Stats();
        const auto result = jit.Run(10);
        Check(result.reason == StopReason::MemoryFault && result.executed == 2 && result.instruction == image.code[2] &&
                  jit.State().regs[15] == kCodeBase + 8 && jit.State().cpsr == 0x38000010 &&
                  jit.Stats().traces == before.traces + 2 && jit.Stats().slow_executions == before.slow_executions + 2,
              "NZCV on NaN redispatch before fault");
    }
}

void VfpResume() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    image.code = {0xEEB70B00,  // vmov d0, #1
                  0xEEB20A41,  // vcvtb.f32.f16 s0, s2 (slow, overwrites half of d0)
                  0xEE302B00,  // vadd d2, d0, d0
                  0xEE303A00,  // vadd s6, s0, s0
                  0xEF000000};
    cpu.State().regs[15] = kCodeBase;
    cpu.Vfp().regs[2] = 0x3C00;
    const auto result = cpu.Run(100);
    const auto& regs = cpu.Vfp().regs;
    Check(result.reason == StopReason::SupervisorCall && result.executed == 5 && regs[4] == 0x3F800000 &&
              regs[5] == 0x40000000 && regs[6] == 0x40000000 && cpu.Stats().slow_executions == 2,
          "S/D overlap after slow VFP");
}

void VfpTransfers() {
    for (bool load : {false, true}) {
        Image image;
        auto code = AllocateCode(16384);
        JitCache cache(image.memory, *code);
        JitCpu cpu(cache);
        const auto direction = load ? 1U << 20 : 0;
        image.code = {0xED840B00 | direction,  // vldr/vstr d0, [r4]
                      0xED841B02 | direction,  // vldr/vstr d1, [r4, #8]
                      0xEF000000,
                      0xECA40B04 | direction,  // vldmia/vstmia r4!, {d0-d1}
                      0xEF000000};
        for (bool multiple : {false, true}) {
            for (bool fault : {false, true}) {
                const unsigned offset = fault ? kDataSize - 8 : 4;
                image.data.fill(42);
                cpu.Vfp().regs.fill(99);
                auto& regs = cpu.State().regs;
                regs[4] = kDataBase + offset;
                regs[15] = kCodeBase + (multiple ? 12 : 0);
                const auto slow = cpu.Stats().slow_executions;
                const auto result = cpu.Run(10);
                if (fault) {
                    Check(result.reason == StopReason::MemoryFault && result.executed == (multiple ? 0 : 1) &&
                              Value(result.fault_address) == kDataBase + kDataSize &&
                              result.instruction == image.code[multiple ? 3 : 1] &&
                              regs[15] == kCodeBase + (multiple ? 12 : 4) && regs[4] == kDataBase + offset,
                          "VFP transfer fault state");
                } else {
                    Check(result.reason == StopReason::SupervisorCall && result.executed == (multiple ? 2 : 3) &&
                              cpu.Stats().slow_executions == slow + 1 &&
                              regs[4] == kDataBase + offset + (multiple ? 16 : 0),
                          "word-aligned VFP transfer path");
                }
                for (unsigned i = 0; i < 4; ++i) {
                    const bool transferred = !fault || (!multiple && i < 2);
                    Check(cpu.Vfp().regs[i] == (load && transferred ? 42U : 99U), "VFP load commit");
                    if (!fault || i < 2)
                        Check(image.data[offset / 4 + i] == (!load && transferred ? 99U : 42U), "VFP store commit");
                }
            }
        }
    }
}

// All architectural state remains observable at the SVC, including cumulative
// flags from a single instruction. Do not let a budget-tail step mask a JIT miss.
struct SimdFixture {
    struct Hooks final : Host {
        VfpState* file = nullptr;
        unsigned calls = 0;

        bool ReadMemory(GuestAddress address, std::uint32_t size, std::uint32_t& value) override {
            if (Value(address) < kDataBase + kDataSize + 4096) return false;
            ++calls;
            if (!(Value(address) & 15)) file->fpscr ^= 0x00400000;
            file->regs[2] = 1;
            value = (Value(address) * 31U) >> (32 - size * 8);
            return true;
        }
    } ref_hooks, jit_hooks;

    Image<> a, b;
    std::unique_ptr<CodeMemory> code = AllocateCode(2 << 20);
    JitCache cache{b.memory, *code};
    JitCpu jit{cache, &jit_hooks};
    Cpu ref{a.memory, &ref_hooks, {.backend = Backend::Reference}};
    Random random{1337};

    SimdFixture() {
        ref_hooks.file = &ref.Vfp();
        jit_hooks.file = &jit.Vfp();
        for (auto& value : a.data)
            value = random.Next();
        b.data = a.data;
    }

    void Load(unsigned count) {
        std::copy_n(a.code.begin(), count, b.code.begin());
        jit.InvalidateCode(GuestAddress{kCodeBase}, count * 4);
    }

    std::uint64_t Run(bool thumb, unsigned offset, unsigned base, std::uint32_t word, bool zeros = false) {
        CpuState state;
        for (auto& r : state.regs)
            r = random.Next();
        state.thread_pointer = random.Next();
        state.regs[9] = base;
        state.regs[15] = kCodeBase + offset * 4;
        state.cpsr = (random.Next() & 0xF80F0000) | (thumb ? 0x30 : 0x10);
        const auto fpscr = random.Next() & 0xFFF0009F;
        state.regs[4] = (fpscr & 0x07F00000) | (random.Next() & 0xF808FFFF);
        ref.State() = jit.State() = state;
        ref.Vfp() = jit.Vfp() = {RandomVfpRegisters(random), fpscr};
        if (zeros) ref.Vfp().regs = jit.Vfp().regs = {};
        const auto before = jit.Stats().slow_executions;
        const auto control = Fpcr(), status = Fpsr();
        const auto expected = ref.Run(512);
        const auto actual = jit.Run(512);
        if (!Same(expected, actual) || ref.State().regs != jit.State().regs || ref.State().cpsr != jit.State().cpsr ||
            ref.State().thread_pointer != jit.State().thread_pointer || !Same(ref.Vfp(), jit.Vfp()) ||
            a.data != b.data || ref_hooks.calls != jit_hooks.calls || control != Fpcr() || status != Fpsr()) {
            std::ostringstream text;
            text << (thumb ? "T32" : "A32") << " SIMD " << std::hex << word << " at " << base << " fpscr " << fpscr
                 << " retired " << expected.executed << "/" << actual.executed;
            ReportVfp(text, ref.Vfp(), jit.Vfp());
            throw std::runtime_error(text.str());
        }
        return jit.Stats().slow_executions - before;
    }
};

void NeonInstructions() {
    SimdFixture fixture;
    auto& random = fixture.random;
    std::vector<std::uint32_t> words;
    for (unsigned i = 0; i < 32768; ++i)
        words.push_back(RandomNeon(random));
    // Enumerate same-length, scalar, miscellaneous, shift and modified-immediate
    // opcodes with even registers. Include both D and Q and the largest shifts.
    for (unsigned u : {0U, 1U << 24})
        for (unsigned q : {0U, 64U})
            for (unsigned op = 0; op < 32; ++op) {
                const unsigned code = (op >> 1) * 256 + (op & 1) * 16;
                const unsigned prefix = 0xF2000004 | u | q;
                for (unsigned size = 0; size < 4; ++size) {
                    words.push_back(prefix | (size << 20) | 2 << 16 | code);
                    words.push_back(prefix | 1 << 23 | (size << 20) | 2 << 16 | code);
                    words.push_back(prefix | 0xB00000 | size << 18 | (op << 7));
                    words.push_back(prefix | 0xB20000 | size << 18 | (op << 7));
                }
                for (unsigned shift : {0U, 8U, 16U, 32U, 64U})
                    words.push_back(prefix | 0x800010 | (shift & 63) << 16 | (shift & 64) << 1 | (op & 15) << 8 |
                                    (op >> 4) << 5);
            }
    for (unsigned i = 0; i < 128; ++i)
        words.push_back(0xEE021B10 | (i >> 3) << 20 | (i & 7) << 5);
    words.insert(words.end(), {0xEEF13A10, 0xEEE14A10, 0xEEE15A10, 0xE1992F9F, 0xE1891F92});
    const auto memory_begin = words.size();
    for (unsigned i = 0; i < 1024; ++i)
        for (unsigned rm : {13U, 15U, 2U}) {
            const auto word = 0xF4090000U | (i & 255) << 4 | (i & 256) << 13 | (i & 512) << 14 | rm;
            NeonTransfer t;
            if (DecodeNeonTransfer(word, t)) {
                words.push_back(word);
                words.push_back(word | 1 << 12);
            }
        }

    for (bool thumb : {false, true}) {
        for (unsigned begin = 0; begin < words.size(); begin += 512) {
            const unsigned count = static_cast<unsigned>(std::min<std::size_t>(512, words.size() - begin));
            for (unsigned i = 0; i < count; ++i) {
                auto w = words[begin + i];
                if (thumb && w == 0xE1992F9F) w = 0xE8592F00;
                if (thumb && w == 0xE1891F92) w = 0xE8492100;
                fixture.a.code[i * 2] = EncodeNeon(w, thumb);
                fixture.a.code[i * 2 + 1] = thumb ? 0xDF00 : 0xEF000000;
            }
            fixture.Load(2 * count);
            for (unsigned i = 0; i < count; ++i) {
                const auto w = words[begin + i];
                const auto slow = fixture.Run(thumb, i * 2, kDataBase, w);
                if (begin + i >= memory_begin) {
                    Check(slow == 1, "NEON transfer");
                    NeonTransfer t;
                    DecodeNeonTransfer(w, t);
                    const auto odd = fixture.Run(thumb, i * 2, kDataBase + 1, w);
                    Check(odd == 1, "unaligned transfer or alignment fault");
                    fixture.Run(thumb, i * 2, kDataBase + 4095, w);
                    fixture.Run(thumb, i * 2, kDataBase + kDataSize - 1, w);
                } else if ((w >> 25) == 0x79) {
                    const auto op = DecodeNeon(w).op;
                    using enum NeonOp;
                    const bool checked = (op >= FAdd && op <= FPMin) || (op >= FGtZ && op <= FLtZ) || op == ToFixed;
                    if (kX64 && checked) {
                        // Keep the random special values above, then require
                        // direct execution on a known admissible input.
                        Check(fixture.Run(thumb, i * 2, kDataBase, w, true) == 1, "NEON zero inputs");
                    } else if (checked || op == FAbs || op == FNeg || op == FromFixed || op == HAdd || op == RHAdd ||
                               op == HSub || op == Gt || op == Ge || op == Shl || op == RShl ||
                               (op >= Max && op <= Mul) || op == PMax || op == PMin || (op >= PAdd && op <= Mlal) ||
                               op == Mlsl || op == Mull || op == PadDL || op == PadAL || (op >= Shr && op <= Sli) ||
                               op == ShrN || (op >= Swp && op <= MovN) || (op >= Cls && op <= Mvn) ||
                               (op >= GtZ && op <= Neg) || op == Ext || (op >= Dup && op <= BicImm) || op == Shll ||
                               op == Rev)
                        Check(slow == 1, "NEON data");
                } else if (w == 0xEEF13A10 || w == 0xEEE14A10)
                    Check(slow == 1, "VFP control");
                else if (w == 0xE1992F9F || w == 0xE1891F92)
                    Check(slow == 1, "word exclusive");
            }
        }
    }
}

void MixedSimd() {
    SimdFixture fixture;
    auto& random = fixture.random;
    for (unsigned i = 0; i < 3000; ++i) {
        const bool thumb = i & 1;
        unsigned count = 0;
        auto& code = fixture.a.code;
        const auto emit = [&](std::uint32_t word) { code[count++] = EncodeNeon(word, thumb); };
        const auto conditional = [&](std::uint32_t word) {
            if (!thumb) {
                emit(word & 0x0FFFFFFF);
                return;
            }
            const auto raw = EncodeNeon(word, true);
            code[count++] = 0xBF08 | raw << 16;  // IT EQ
            code[count++] = 0xBF000000 | (raw >> 16);
        };
        // Exercise the operand check, then a conditional join with live S/D/Q aliases.
        emit(0xEE320A04);  // vadd s0,s4,s8
        emit(i & 2 ? 0xF2220F44 : 0xF2020D44);
        emit(0xEE310B02);  // vadd d0,d1,d2
        conditional(0xEE001A10);
        emit(0xF2020D44);
        emit(0xF4296A8F);  // vld1.32 {d6,d7},[r9]
        emit(0xF2020D44);
        emit(0xEEF13A10);
        emit(0xEEE14A10);
        emit(0xEEF15A10);
        for (unsigned j = 0; j < 70; ++j) {
            switch (random.Below(10)) {
            case 0: conditional(thumb ? RandomNeon(random) : 0xEE310A01); break;
            case 1: emit(thumb ? 0xF1000001 : 0xE2800001); break;  // add r0,r0,#1
            case 2: emit(0xEEF13A10); break;
            case 3: emit(0xEEE14A10); break;
            case 4: emit(random.Below(2) ? 0xF429038F : 0xF409028F); break;
            case 5: emit(0xF2020D44); break;
            case 6: emit(0xEE310A01); break;
            case 7: emit(RandomVfp(random, 9, false)); break;
            default: emit(RandomNeon(random)); break;
            }
        }
        code[count++] = thumb ? 0xDF00 : 0xEF000000;
        fixture.Load(count);
        constexpr unsigned offsets[] = {0, 3, 4091, kDataSize - 7, kDataSize + 4096};
        fixture.Run(thumb, 0, kDataBase + offsets[(i / 2) % 5], i);
    }
    Check(fixture.jit_hooks.calls != 0, "NEON hook not reached");
}

void NeonFloatEdges() {
    SimdFixture fixture;
    auto& jit = fixture.jit;
    auto& ref = fixture.ref;
    const auto run = [&](std::initializer_list<unsigned> words, VfpState fp, unsigned replays) {
        std::copy(words.begin(), words.end(), fixture.a.code.begin());
        fixture.a.code[words.size()] = 0xEF000000;
        fixture.Load(static_cast<unsigned>(words.size() + 1));
        CpuState state{};
        state.regs[15] = kCodeBase;
        state.cpsr = 0xB0000010;
        jit.State() = ref.State() = state;
        jit.Vfp() = ref.Vfp() = fp;
        const auto before = jit.Stats().slow_executions;
        const auto control = Fpcr(), status = Fpsr();
        const auto a = ref.Run(32), b = jit.Run(32);
        Check(Same(a, b) && b.reason == StopReason::SupervisorCall && b.executed == words.size() + 1 &&
                  ref.State().regs == jit.State().regs && ref.State().cpsr == jit.State().cpsr &&
                  Same(ref.Vfp(), jit.Vfp()) && control == Fpcr() && status == Fpsr(),
              "NEON result and environment");
        Check(jit.Stats().slow_executions == before + 1 + (kX64 ? replays : 0), "NEON result guard");
    };
    constexpr unsigned mul = 0xF3020D54, mla = 0xF2020D54, add = 0xF2020D44;
    VfpState fp{};
    auto& v = fp.regs;
    v[4] = 0x3FC00000;
    v[8] = 0x40000000;
    v[5] = 0x80000000;
    v[9] = 0x3F800000;
    v[6] = v[10] = 0x3F800000;
    v[7] = 0x3F800000;
    // Move the exceptional lane through all four positions, retaining
    // ordinary products and signed zero in the same instruction.
    for (auto op : {mul, mla}) {
        run({op}, fp, 0);
        for (unsigned lane = 0; lane < 4; ++lane) {
            for (auto pair : {std::pair{0x00800000U, 0x00800000U}, std::pair{0x00000001U, 0x40000000U},
                              std::pair{0x7FC01234U, 0x3F800000U}, std::pair{0x00800001U, 0x3F7FFFFEU}}) {
                auto input = fp;
                input.regs[4 + lane] = pair.first;
                input.regs[8 + lane] = pair.second;
                run({op}, input, 1);
                if (pair.first == 0x00800000) Check(jit.Vfp().fpscr == 8, "flushed product must not add IXC");
            }
        }
    }
    // Mix a zero factor and actual underflow in the same vector. A
    // previous inexact must survive the speculative multiply rollback.
    auto mixed = fp;
    mixed.regs[6] = mixed.regs[10] = 0x00800000;
    mixed.regs[7] = 0x7FC00001;
    mixed.regs[11] = 1;
    run({mul}, mixed, 1);
    mixed.regs[7] = 0x3F800000;
    mixed.regs[11] = 0;
    mixed.regs[12] = 0x3F800000;
    mixed.regs[16] = 0x33800000;
    run({0xF206AD48, mul}, mixed, 1);
    Check(jit.Vfp().fpscr == 0x18, "prior IXC lost on NEON rollback");
    v[4] = v[9] = 0;
    v[5] = v[8] = 0x80000000;
    run({0xF2020F44, 0xF2226F44}, fp, 0);  // vmax q0,q1,q2; vmin q3,q1,q2
    Check(!jit.Vfp().regs[0] && !jit.Vfp().regs[1] && jit.Vfp().regs[12] == 0x80000000 &&
              jit.Vfp().regs[13] == 0x80000000,
          "NEON min and max signed zeros");
    v[4] = 0x7FC00001;
    run({0xF2020F44}, fp, 1);
    Check(!jit.Vfp().fpscr, "quiet NaN must not signal invalid");
    // VEXT leaves D3 in the high half of the cached D2 view.
    v[4] = v[8] = 0x3F800000;
    v[6] = 0x7F800001;
    run({0xF2B22003, 0xF2020D04}, fp, 0);
    Check(!jit.Vfp().fpscr && jit.Vfp().regs[0] == 0x40000000, "inactive D lanes affected FPSCR");
    v[6] = 0;
    v[8] = 0x33800000;  // half an ulp at 1.0
    for (unsigned mode : {0U, 0x01000000U, 0x00400000U, 0x01400000U}) {
        fp.fpscr = mode;
        run({0xEE326A04, add, 0xEE327A04, add, 0xEEF13A10}, fp, mode >> 24 ? 2 : 0);
        Check(jit.Vfp().regs[0] == 0x3F800000 && jit.State().regs[3] == (mode | 16), "NEON rounding mode");
    }
}

void SimdStatus() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    image.code = {0xEE320A04,  // vadd s0,s4,s8
                  0xF2020D44,  // vadd q0,q1,q2
                  0xEEF13A10,  // vmrs r3,fpscr
                  0xEEE14A10,  // vmsr fpscr,r4
                  0xEEF15A10,  // vmrs r5,fpscr
                  0xEF000000};
    const auto host_control = Fpcr(), host_status = Fpsr();
    for (unsigned mode : {0U, 0x03000000U, 0x00400000U}) {
        for (unsigned change : {0U, 0x100000U, 0x10000U, 0x01000000U}) {
            auto& r = cpu.State().regs;
            auto& fp = cpu.Vfp();
            fp = {};
            fp.regs[4] = 0x80000001;  // flush to negative zero
            fp.regs[8] = 0x80000000;
            fp.regs[5] = 0xFF800001;  // signalling NaN
            fp.fpscr = mode | 0xA8000002;
            r[15] = kCodeBase;
            r[4] = (mode ^ change) | 0x50000000;
            const auto before = cpu.Stats().slow_executions;
            const auto result = cpu.Run(100);
            Check(result.executed == 6 && fp.regs[0] == 0x80000000 && fp.regs[1] == 0x7FC00000 &&
                      r[3] == (mode | 0xA8000083) && r[4] == r[5] && fp.fpscr == r[5] && Fpcr() == host_control &&
                      Fpsr() == host_status,
                  "NEON flags, signed zero and VMSR replacement");
            if (change != 0x10000U)
                Check(cpu.Stats().slow_executions == before + 1 + (change != 0) + (kX64 ? 1 + ((mode >> 24) & 1) : 0),
                      "VMSR control guard");
        }
    }
}

void ConcurrentExclusive(bool mixed) {
    Image image;
    auto code = AllocateCode(65536);
    JitCache cache(image.memory, *code);
    image.code = {0xE1902F9F, 0xE2822001, 0xE1801F92, 0xE3510000, 0x1AFFFFFA, 0xE2533001, 0x1AFFFFF8, 0xEF000000};
    constexpr unsigned iterations = 20000;
    std::barrier start(4);
    std::array<std::thread, 4> workers;
    std::array<bool, 4> ok{};
    for (unsigned i = 0; i < 4; ++i) {
        workers[i] = std::thread([&, i] {
            const auto run = [&](auto& cpu) {
                auto& r = cpu.State().regs;
                r[0] = kDataBase;
                r[3] = iterations;
                r[15] = kCodeBase;
                start.arrive_and_wait();
                // A descheduled owner may leave competitors spinning on an odd version.
                for (unsigned slice = 0; slice < 64; ++slice) {
                    const auto result = cpu.Run(1000000);
                    if (result.reason != StopReason::BudgetExhausted)
                        return result.reason == StopReason::SupervisorCall;
                    std::this_thread::yield();
                }
                return false;
            };
            if (mixed && !i) {
                Cpu ref(image.memory, nullptr, {.backend = Backend::Reference});
                ok[i] = run(ref);
            } else {
                JitCpu jit(cache);
                const bool completed = run(jit);
                const auto slow = jit.Stats().slow_executions;
                ok[i] = completed && slow <= 1;
            }
        });
    }
    for (auto& worker : workers)
        worker.join();
    Check(std::all_of(ok.begin(), ok.end(), [](bool done) { return done; }) &&
              image.data[0] == iterations * workers.size(),
          "shared exclusive counter");
}

void ExclusiveCallbacks() {
    struct Monitor final : Host {
        unsigned reads = 0, stores = 0;

        bool ReadExclusive(GuestAddress addr, std::uint32_t size, std::uint64_t& value) override {
            ++reads;
            value = 123;
            return Value(addr) == kDataBase && size == 4;
        }

        bool CompareExchange(GuestAddress addr, std::uint32_t size, std::uint64_t expected, std::uint64_t desired,
                             bool& exchanged) override {
            ++stores;
            exchanged = expected == 123;
            return Value(addr) == kDataBase && size == 4 && desired == 124;
        }
    };

    for (bool direct_read : {false, true}) {
        Image image;
        Monitor host;
        image.code = {0xE1902F9F, 0xE2822001, 0xE1801F92, 0xEF000000};
        image.data[0] = 123;
        auto* other = image.data.data() + AddressSpace::kPageSize / 4;
        image.memory.SetDataPage(GuestAddress{kDataBase}, direct_read ? image.data.data() : nullptr, other);
        auto code = AllocateCode(16384);
        JitCache cache(image.memory, *code);
        JitCpu cpu(cache, &host);
        auto& state = cpu.State();
        state.regs[0] = kDataBase;
        state.regs[15] = kCodeBase;
        state.cpsr = 0xB0000010;
        const auto result = cpu.Run(16);
        Check(result.reason == StopReason::SupervisorCall && result.executed == 4 && state.regs[1] == 0 &&
                  state.regs[2] == 124 && state.cpsr == 0xB0000010 && host.reads == unsigned(!direct_read) &&
                  host.stores == 1 && image.data[0] == 123 && *other == 0 &&
                  cpu.Stats().slow_executions == 2 + host.reads && cpu.Stats().traces == 2 + host.reads,
              "exclusive callback or redispatch");
    }
}

void ExclusiveReservation() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    Cpu peer(image.memory, nullptr, {.backend = Backend::Reference});
    // A self-loop gives the first Run an exact one-trace budget. Follow it
    // with a separate STREX entry so both halves enter the JIT.
    image.code = {0xE1902F9F, 0xEAFFFFFD, 0xE1801F92, 0xEF000000, 0xF57FF01F, 0xE1801F92, 0xEF000000};
    auto& r = cpu.State().regs;
    for (unsigned i = 0; i < 6; ++i) {
        r[0] = kDataBase;
        r[15] = kCodeBase;
        const auto slow = cpu.Stats().slow_executions;
        const auto load = cpu.Run(i == 5 ? 1 : 2);
        Check(load.reason == StopReason::BudgetExhausted && r[2] == image.data[0], "LDREX budget");
        r[15] = kCodeBase + (i == 1 ? 16 : 8);
        if (i == 0) cpu.InvalidateCode(GuestAddress{kCodeBase}, sizeof(image.code));
        if (i == 2) cpu.ClearExclusive();
        if (i == 3) ++image.data[0];
        if (i == 4) {
            peer.State().regs[0] = kDataBase;
            peer.State().regs[15] = kCodeBase;
            peer.Run(1);
            peer.State().regs[15] = kCodeBase + 8;
            Check(peer.Run(5).reason == StopReason::SupervisorCall && !peer.State().regs[1], "same-value peer store");
        }
        r[2] += 7;
        const auto old = image.data[0];
        const bool success = i == 0 || i == 5;
        Check(cpu.Run(10).reason == StopReason::SupervisorCall && r[1] == !success &&
                  image.data[0] == (success ? old + 7 : old) && cpu.Stats().slow_executions == slow + 1,
              "STREX reservation");
    }
    // T32 word offset, nonzero NZCV and both misaligned fault directions.
    image.code = {std::rotl(0xE8502F02U, 16), std::rotl(0xE8402102U, 16), 0xDF00};
    cpu.InvalidateCode(GuestAddress{kCodeBase}, sizeof(image.code));
    image.data[2] = 123;
    cpu.State().cpsr = 0xB0000030;
    r[15] = kCodeBase;
    const auto before = cpu.Stats().slow_executions;
    Check(cpu.Run(10).executed == 3 && r[2] == 123 && !r[1] && cpu.State().cpsr == 0xB0000030 &&
              cpu.Stats().slow_executions == before + 1,
          "T32 exclusive offset");
    for (unsigned i = 0; i < 2; ++i) {
        r[0] = kDataBase + 1;
        r[15] = kCodeBase + i * 4;
        const auto saved = r;
        const auto fault = cpu.Run(10);
        Check(fault.reason == StopReason::MemoryFault && fault.fault_address == GuestAddress{kDataBase + 9} &&
                  fault.fault_access == (i ? AccessType::Write : AccessType::Read) && r == saved,
              "unaligned exclusive");
    }
}

// Keep the shifter carry, both arithmetic polarities and a conditional
// flag writer observable across a join. Include nonzero high count bytes.
void ShiftAndCarry() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu jit(cache);
    Cpu ref(image.memory, nullptr, {.backend = Backend::Reference});
    for (unsigned type = 0; type < 4; ++type) {
        image.code = {0xE1B07110 | (type << 5),  // movs r7, r0, <shift> r1
                      0xE0B38004,                // adcs r8, r3, r4
                      0x80D85004,                // sbcshi r5, r8, r4
                      0x90A86004,                // adcls r6, r8, r4
                      0xE0D32004,                // sbcs r2, r3, r4
                      0x80A22004,                // adchi r2, r2, r4
                      0xEF000000};
        jit.InvalidateCode(GuestAddress{kCodeBase}, sizeof(image.code));
        for (auto count : {0U, 1U, 31U, 32U, 33U, 64U, 255U, 256U, 287U}) {
            for (auto x : {0U, 1U, 0x80000000U, 0xFFFFFFFFU}) {
                CpuState s{};
                s.regs[0] = 0x80000003;
                s.regs[1] = count;
                s.regs[3] = x;
                s.regs[4] = 0x80000000;
                s.regs[15] = kCodeBase;
                s.cpsr = 0x180F0010 | ((x & 1) << 29);
                ref.State() = jit.State() = s;
                const auto before = jit.Stats().slow_executions;
                const auto expected = ref.Run(16);
                const auto result = jit.Run(16);
                Check(Same(expected, result) && result.executed == 7 && ref.State().regs == jit.State().regs &&
                          ref.State().cpsr == jit.State().cpsr && jit.Stats().slow_executions == before + 1,
                      "shift carry and conditional arithmetic");
            }
        }
    }
}

void WrappedAddress() {
    Image image;
    auto code = AllocateCode(4096);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    image.code = {0xE7B9B00A,  // ldr r11, [r9, r10]!
                  0xE589B004,  // str r11, [r9, #4]
                  0xEF000000};
    image.data[0] = 0x12345678;
    auto& r = cpu.State().regs;
    r[9] = 0xFFFFFFFC;
    r[10] = kDataBase + 4;
    r[15] = kCodeBase;
    const auto result = cpu.Run(16);
    Check(result.reason == StopReason::SupervisorCall && result.executed == 3 && r[9] == kDataBase &&
              r[11] == image.data[0] && image.data[1] == image.data[0] && cpu.Stats().slow_executions == 1,
          "32-bit indexed address wrap and writeback");
}

void WordSequence() {
    // The first 36 operations retire before a protected page. SlowNext must
    // cross an x64 exit group without losing a step or changing its refund.
    constexpr unsigned page = AddressSpace::kPageSize;
    for (bool load : {false, true}) {
        Image image;
        auto code = AllocateCode(16384);
        JitCache cache(image.memory, *code);
        JitCpu cpu(cache);
        for (unsigned i = 0; i < 40; ++i)
            image.code[i] = (load ? 0xE5901000U : 0xE5801000U) | (4 * i);
        image.code[40] = 0xEF000000;
        for (unsigned mode = 0; mode < 3; ++mode) {
            const bool fault = mode == 2;
            if (fault)
                Check(image.memory.Map(GuestAddress{kDataBase + page}, image.data.data() + page / 4, page,
                                       load ? Permission::Write : Permission::Read),
                      "word sequence protection");
            const auto index = mode ? page / 4 - 36 : 0;
            for (unsigned i = 0; i < 40; ++i)
                image.data[index + i] = i;
            auto& r = cpu.State().regs;
            r[0] = kDataBase + index * 4;
            r[1] = 123;
            r[15] = kCodeBase;
            const auto slow = cpu.Stats().slow_executions;
            const auto result = cpu.Run(64);
            const unsigned done = fault ? 36 : 40;
            Check(result.reason == (fault ? StopReason::MemoryFault : StopReason::SupervisorCall) &&
                      result.executed == done + !fault && r[15] == kCodeBase + 4 * result.executed &&
                      r[1] == (load ? done - 1 : 123),
                  "word sequence retirement");
            if (fault)
                Check(result.instruction == image.code[done] && Value(result.fault_address) == kDataBase + page &&
                          result.fault_access == (load ? AccessType::Read : AccessType::Write),
                      "word sequence fault");
            for (unsigned i = 0; i < 40; ++i)
                Check(image.data[index + i] == (!load && i < done ? 123 : i), "word sequence effects");
            if (kX64)
                Check(cpu.Stats().slow_executions == slow + (mode ? result.executed + fault : 1),
                      "word sequence shared check");
        }
    }
}

void SharedPageChecks() {
    constexpr auto page = AddressSpace::kPageSize;
    constexpr auto other = kDataBase + 2 * page;
    constexpr auto hook = kDataBase + kDataSize;

    struct Remap : Host {
        Image<>& image;

        explicit Remap(Image<>& image) : image(image) {}

        bool ReadMemory(GuestAddress address, std::uint32_t size, std::uint32_t& value) override {
            if (Value(address) != hook || size != 4) return false;
            auto* p = image.data.data() + 2 * page / 4;
            image.memory.SetDataPage(GuestAddress{kDataBase}, p, p);
            value = 42;
            return true;
        }
    };

    Image a, b, c;
    Remap ha(a), hb(b), hc(c);
    // Each cache region must accommodate a maximum-size trace to enable grouped checks.
    auto code = AllocateCode(kX64 ? 1 << 19 : 1 << 18);
    JitCache cache(b.memory, *code);
    JitCpu jit(cache, &hb);
    Cpu ref(a.memory, &ha, {.backend = Backend::Reference});

    Cpu interpreter(c.memory, &hc);

    enum Mapping { Normal, ReadOnly, Split, Alias, Missing };

    for (bool thumb : {false, true}) {
        const auto run = [&](std::initializer_list<std::uint32_t> arm, std::initializer_list<std::uint16_t> t16,
                             unsigned offset, Mapping mapping = Normal, bool fault = false, bool direct = false) {
            a.code.fill(thumb ? 0xDF00DF00 : 0xEF000000);
            if (thumb)
                std::memcpy(a.code.data(), t16.begin(), t16.size() * 2);
            else
                std::copy(arm.begin(), arm.end(), a.code.begin());
            c.code = b.code = a.code;
            interpreter.InvalidateCode(GuestAddress{kCodeBase}, sizeof(c.code));
            jit.InvalidateCode(GuestAddress{kCodeBase}, sizeof(b.code));
            for (int pass = 0; pass < 2; ++pass) {
                for (auto* image : {&a, &b, &c}) {
                    auto* p = image->data.data();
                    image->data.fill(0xAAAAAAAA);
                    p[0] = other;
                    p[2 * page / 4] = 0xDEADBEEF;
                    auto* alias = p + 2 * page / 4;
                    image->memory.SetDataPage(GuestAddress{kDataBase}, mapping == Alias ? alias : p,
                                              mapping == ReadOnly                    ? nullptr
                                              : mapping == Split || mapping == Alias ? alias
                                                                                     : p);
                    auto* next = p + page / 4;
                    if (mapping == Missing)
                        Check(image->memory.Unmap(GuestAddress{kDataBase + page}, page), "unmap next page");
                    else
                        image->memory.SetDataPage(GuestAddress{kDataBase + page}, next, next);
                }
                CpuState state{};
                state.regs = {kDataBase + offset, 0x11223344, 0, hook, other};
                state.regs[15] = kCodeBase;
                state.cpsr = thumb ? 0x70000030 : 0x70000010;
                interpreter.State() = ref.State() = jit.State() = state;
                const auto before = jit.Stats();
                const auto slow = interpreter.Stats().slow_executions;
                const auto expected = ref.Run(64);
                const auto actual = jit.Run(64);
                Check(expected.reason == (fault ? StopReason::MemoryFault : StopReason::SupervisorCall) &&
                          Same(expected, actual) && ref.State().regs == jit.State().regs &&
                          ref.State().cpsr == jit.State().cpsr && a.data == b.data,
                      "shared page check state and effects");
                const auto interpreted = interpreter.Run(1000);
                Check(Same(expected, interpreted) && ref.State().regs == interpreter.State().regs &&
                          ref.State().cpsr == interpreter.State().cpsr && a.data == c.data,
                      "interpreter page check state and effects");
                if (!pass && direct && mapping != ReadOnly) {
                    const bool retry = mapping == Split || offset == page - 4 || (!kX64 && mapping == Alias);
                    Check(jit.Stats().traces == before.traces + 1 + retry, "unexpected grouped check retry count");
                }
                if (pass && direct) {
                    // x64 bias tables can address both aliases directly after any retry.
                    const unsigned exits = kX64 ? 1 : mapping == Alias ? 4 : mapping == Split ? 2 : 1;
                    Check(jit.Stats().slow_executions == before.slow_executions + exits &&
                              jit.Stats().traces == before.traces,
                          "unexpected JIT page fallback");
                    if (!kX64)
                        Check(interpreter.Stats().slow_executions == slow + exits,
                              "unexpected interpreter page fallback");
                }
            }
        };
        // STR, STR pre-indexed with writeback. A later fault preserves the first store and the original base.
        run({0xE5801000, 0xE5A01004}, {0x6001, 0xF840, 0x1F04}, page - 4, Missing, true);
        Check(b.data[page / 4 - 1] == 0x11223344 && jit.State().regs[0] == kDataBase + page - 4,
              "shared page check writeback before fault");
        run({0xE5801000, 0xE5902004}, {0x6001, 0x6842}, page - 4, Normal, false, true);
        // The strictest alignment belongs to the word, not the lowest byte.
        run({0xE5C01000, 0xE5902003}, {0x7001, 0xF8D0, 0x2003}, page - 7, Normal, false, true);
        run({0xE5801000, 0xE5902004}, {0x6001, 0x6842}, page - 6, Missing, true);
        run({0xE5C01000, 0xE5902000}, {0x7001, 0x6802}, page - 2);
        // Post-index, then subtract four and read back the value just stored.
        run({0xE4801004, 0xE2400004, 0xE5902000}, {0xF840, 0x1B04, 0x3804, 0x6802}, 8, Normal, false, true);
        // Load, store and reload the same address, with independent read and write mappings.
        for (auto mapping : {ReadOnly, Split, Alias, Normal})
            run({0xE5902000, 0xE5801000, 0xE5906000}, {0x6802, 0x6001, 0x6806}, 0, mapping, mapping == ReadOnly, true);
        run({0xE5902000, 0xE5935000, 0xE5906000}, {0x6802, 0x681D, 0x6806}, 0);
        Check(jit.State().regs[2] == other && jit.State().regs[5] == 42 && jit.State().regs[6] == 0xDEADBEEF,
              "shared page check reused a pointer after remapping");
        // LDR r0,[r0] and MOVEQ r0,r4 (in IT on Thumb) both end the old base's lifetime.
        run({0xE5902000, 0xE5900000, 0xE5906000}, {0x6802, 0x6800, 0x6806}, 0);
        run({0xE5902000, 0xE8900003, 0xE5906000}, {0x6802, 0xE890, 0x0003, 0x6806}, 0);
        run({0xE5902000, 0x01A00004, 0xE5906000}, {0x6802, 0xBF08, 0x4620, 0x6806}, 0);
        // Taken BEQ skips a store to a read-only page.
        run({0xE5902000, 0x0A000000, 0xE5801000}, {0x6802, 0xD000, 0x6001}, 0, ReadOnly, false, true);
        run({0xE5C01000, 0xE5D02001}, {0x7001, 0x7842}, 1, Normal, false, true);
    }
}

void ChangeDirectBase() {
    struct Switch : Host {
        Image<>* current;
        Image<>* replacement;

        SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t imm) override {
            if (!imm) return SupervisorAction::Stop;
            auto& memory = current->memory;
            auto* data = replacement->data.data();
            memory.SetDirectBase(replacement->arena.Base());
            memory.SetDataPage(GuestAddress{kDataBase}, data, data);
            memory.SetDirectBase(replacement->arena.Base());  // must preserve the newly published permission
            return SupervisorAction::Continue;
        }
    } host;

    Image first, second;
    host.current = &first;
    host.replacement = &second;
    // LDR before SVC, then load the republished page and a page still backed by the old reservation.
    first.code = {0xE5901000, 0xEF000001, 0xE5902000, 0xE5934000, 0xEF000000};
    constexpr auto page = AddressSpace::kPageSize;
    first.data[0] = 11;
    second.data[0] = 22;
    first.data[page / 4] = 33;
    second.data[page / 4] = 44;
    auto code = AllocateCode(1 << 16);
    JitCache cache(first.memory, *code);
    JitCpu jit(cache, &host);
    Cpu interpreter(first.memory, &host);
    const auto run = [&](auto& cpu) {
        first.memory.SetDirectBase(first.arena.Base());
        auto* p = first.data.data();
        first.memory.SetDataPage(GuestAddress{kDataBase}, p, p);
        first.memory.SetDataPage(GuestAddress{kDataBase + page}, p + page / 4, p + page / 4);
        auto& r = cpu.State().regs;
        r[0] = kDataBase;
        r[3] = kDataBase + page;
        r[15] = kCodeBase;
        const auto before = cpu.Stats().slow_executions;
        const auto result = cpu.Run(1000);
        Check(result.reason == StopReason::SupervisorCall && result.executed == 5 && r[1] == 11 && r[2] == 22 &&
                  r[4] == 33,
              "stale direct base after SVC");
        if (!kX64) Check(cpu.Stats().slow_executions == before + 3, "direct permissions after base change");
    };
    run(jit);
    run(interpreter);
}

void MultipleTransfers() {
    constexpr auto page = AddressSpace::kPageSize;
    for (bool load : {false, true}) {
        Image image;
        auto code = AllocateCode(16384);
        JitCache cache(image.memory, *code);
        JitCpu cpu(cache);
        // ldmia r4!, {r0-r2} or stmia r4!, {r0, lr, pc}
        image.code = {load ? 0xE8B40007U : 0xE8A4C001U, 0xEF000000};
        for (unsigned offset : {page - 12, 1U, page - 8, page - 4}) {
            const bool fault = offset == page - 4;
            if (fault) {
                Check(image.memory.Map(GuestAddress{kDataBase + page}, image.data.data() + page / 4, page,
                                       load ? Permission::Write : Permission::Read),
                      "protect last page");
            }
            CpuState before;
            before.regs = {1, 2, 3, 0, kDataBase + offset};
            before.regs[14] = 0x11223344;
            before.regs[15] = kCodeBase;
            before.cpsr = 0xB0000010;
            cpu.State() = before;
            image.data.fill(0xCCCCCCCC);
            auto expected = image.data;
            const auto slow = cpu.Stats().slow_executions;
            const auto result = cpu.Run(10);
            const auto& after = cpu.State();
            Check(after.cpsr == before.cpsr, "multiple transfer flags");
            if (fault) {
                Check(result.reason == StopReason::MemoryFault && result.executed == 0 &&
                          result.instruction == image.code[0] && Value(result.fault_address) == kDataBase + page &&
                          result.fault_access == (load ? AccessType::Read : AccessType::Write) &&
                          after.regs == before.regs && image.data == expected,
                      "partial multiple transfer on fault");
                continue;
            }
            if (load)
                std::memcpy(before.regs.data(), reinterpret_cast<const char*>(expected.data()) + offset, 12);
            else {
                const std::uint32_t words[] = {before.regs[0], before.regs[14], kCodeBase + 8};
                std::memcpy(reinterpret_cast<char*>(expected.data()) + offset, words, sizeof(words));
            }
            before.regs[4] += 12;
            before.regs[15] += 8;
            Check(result.reason == StopReason::SupervisorCall && result.executed == 2 && after.regs == before.regs &&
                      image.data == expected,
                  "multiple transfer result");
            Check(cpu.Stats().slow_executions - slow == (offset == page - 12 ? 1 : 2), "multiple transfer path");
        }
    }
}

void PredictedReturn() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    image.code = {0xEB000002,  // bl function
                  0xE2922001,  // adds r2, r2, #1 (kills NZCV on the predicted path)
                  0xEF000001, 0xEF000002,
                  0xE2500001,   // function: subs r0, r0, #1
                  0xE8BD8002};  // pop {r1, pc}
    for (bool hit : {true, false}) {
        image.data[0] = 42;
        image.data[1] = kCodeBase + (hit ? 4 : 12);
        auto& s = cpu.State();
        s = {};
        s.regs[0] = 1;
        s.regs[13] = kDataBase;
        s.regs[15] = kCodeBase;
        const auto result = cpu.Run(5);
        Check(result.reason == StopReason::SupervisorCall && result.svc_immediate == (hit ? 1U : 2U) &&
                  result.executed == (hit ? 5 : 4) && s.regs[0] == 0 && s.regs[1] == 42 && s.regs[2] == unsigned(hit) &&
                  s.regs[13] == kDataBase + 8 && s.regs[14] == kCodeBase + 4 &&
                  s.regs[15] == kCodeBase + (hit ? 12 : 16) && s.cpsr == (hit ? 0x10U : 0x60000010U),
              "predicted return state");
        Check(cpu.Stats().traces == (hit ? 1 : 2) && cpu.Stats().slow_executions == (hit ? 1 : 2), "return path");
    }
}

void SharedBranchTarget() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    // Two independent branches to the same MOV / SVC pair.
    image.code = {0xEA000001, 0xEA000000, 0xE7F000F0, 0xE3A00003, 0xEF000000};
    const auto run = [&](unsigned index, unsigned value) {
        cpu.State().regs[15] = kCodeBase + index * 4;
        cpu.State().regs[0] = 0;
        const auto result = cpu.Run(100);
        Check(result.reason == StopReason::SupervisorCall && result.executed == (index == 3 ? 2U : 3U) &&
                  cpu.State().regs[0] == value,
              "shared branch target");
    };
    run(0, 3);
    run(1, 3);
#if defined(_M_X64) || defined(__x86_64__)
    const auto before = cpu.Stats().traces;
    run(3, 3);
    Check(cpu.Stats().traces == before, "second branch did not share the suffix");
#endif
    image.code[3] = 0xE3A00007;
    cache.InvalidateCode(GuestAddress{kCodeBase + 12}, 4);
    run(1, 7);
    run(0, 7);
}

void SupervisorAndInvalidation() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);

    struct Hooks final : Host {
        JitCpu* cpu = nullptr;

        SupervisorAction OnSupervisorCall(CpuState& state, std::uint32_t imm) override {
            if (imm == 2) return SupervisorAction::Stop;
            Check(imm == 1 && state.regs[15] == kCodeBase + 4, "svc pc");
            cpu->InvalidateCode(GuestAddress{kCodeBase}, 16);
            state.regs[15] += 4;
            return SupervisorAction::Continue;
        }
    } hooks;

    JitCpu cpu(cache, &hooks), other(cache);
    hooks.cpu = &cpu;
    image.code = {0xEF000001, 0xE7F000F0, 0xE3A00003, 0xEF000002};
    cpu.State().regs[15] = kCodeBase;
    auto result = cpu.Run(100);
    Check(result.reason == StopReason::SupervisorCall && result.svc_immediate == 2 && result.executed == 3 &&
              cpu.State().regs[0] == 3 && cpu.State().regs[15] == kCodeBase + 16,
          "svc redirect");
    other.State().regs[15] = kCodeBase + 8;
    Check(other.Run(100).executed == 2 && other.Stats().traces == 0, "shared entry");
    image.code[2] = 0xE3A00007;
    other.InvalidateCode(GuestAddress{kCodeBase + 8}, 4);
    cpu.State().regs[15] = kCodeBase + 8;
    Check(cpu.Run(100).executed == 2 && cpu.State().regs[0] == 7, "stale translation");

    image.code[4] = 0xE12FFF1E;  // bx lr with LR zero must miss even on an empty jump table
    cpu.State().regs[15] = kCodeBase + 16;
    result = cpu.Run(10);
    Check(result.reason == StopReason::FetchFault && result.executed == 1 && cpu.State().regs[15] == 0,
          "empty indirect slot");
}

void RangeAndCallbacks() {
    Image image;
    auto code = AllocateCode(4096);
    JitCache cache(image.memory, *code);

    struct Hooks final : Host {
        Image<>* image;
        JitCache* cache;
        JitCpu* nested;
        unsigned change = 0;

        SupervisorAction OnSupervisorCall(CpuState& state, std::uint32_t imm) override {
            if (!imm) return SupervisorAction::Stop;
            image->code[0] = 0xE3A00007;
            cache->InvalidateCode(GuestAddress{kCodeBase}, 1);
            state.regs[15] = kCodeBase;
            return SupervisorAction::Continue;
        }

        bool ReadMemory(GuestAddress, std::uint32_t, std::uint32_t& value) override {
            value = 42;
            if (change) {
                image->code[change] = 0xE3A00009;
                cache->InvalidateCode(GuestAddress{kCodeBase + 4 * change + 3}, 1);
                if (change == 9) {
                    for (unsigned i = 32; i < 512; ++i) {
                        nested->State().regs[15] = kCodeBase + i * 4;
                        Check(nested->Run(10).reason == StopReason::SupervisorCall, "nested translation");
                    }
                    Check(nested->Stats().flushes != 0, "callback did not recycle code");
                }
            }
            return true;
        }
    } hooks;

    JitCpu cpu(cache, &hooks), nested(cache);
    hooks.image = &image;
    hooks.cache = &cache;
    hooks.nested = &nested;
    image.code.fill(0xEF000000);
    image.code[0] = 0xEF000001;
    image.code[4] = image.code[8] = 0xE5941000;  // ldr r1, [r4]
    image.code[5] = image.code[9] = 0xE3A00001;
    image.code[12] = 0xEB000006;  // bl to word 20
    image.code[16] = 0xE3A00002;  // independent function between caller and callee
    image.code[20] = 0xE3A00003;
    image.code[21] = 0xE12FFF1E;
    const auto run = [&](unsigned word, unsigned expected, unsigned count) {
        auto& s = cpu.State();
        s = {};
        s.regs[15] = kCodeBase + 4 * word;
        const auto result = cpu.Run(100);
        Check(result.reason == StopReason::SupervisorCall && result.executed == count && s.regs[0] == expected,
              "invalidation result");
    };
    run(0, 7, 3);  // SVC replaced itself
    run(12, 3, 4);
    run(16, 2, 2);
    const auto before = cpu.Stats().traces;
    image.code[20] = 0xE3A00004;
    cache.InvalidateCode(GuestAddress{kCodeBase + 81}, 1);
    run(16, 2, 2);
    Check(cpu.Stats().traces == before, "unrelated translation dropped");
    run(12, 4, 4);
    Check(cpu.Stats().traces == before + 1, "inlined callee survived");
    run(5, 1, 2);
    const auto links = cpu.Stats().link_exits;
    run(4, 1, 3);
    run(4, 1, 3);
    Check(cpu.Stats().link_exits == links + 1, "successor was not linked");
    hooks.change = 5;
    run(4, 9, 3);  // load callback invalidated the linked successor
    hooks.change = 9;
    run(8, 9, 3);  // callback recycled the current trace before returning
}

void ConcurrentRewrite(std::size_t bytes, bool recycle) {
    Image image;
    auto code = AllocateCode(bytes);
    JitCache cache(image.memory, *code);
    constexpr unsigned functions = 16, stride = 32, readers = 4, changes = 3072;
    std::array<std::atomic<unsigned>, functions> versions{};
    for (unsigned i = 0; i < functions; ++i) {
        auto* f = &image.code[i * stride];
        f[0] = 0x1A000002;  // bne to word 4 (patched direct exit)
        f[1] = 0xEF000001;
        f[4] = 0xEB00000A;  // bl to word 16
        f[5] = 0xE12FFF34;  // blx r4
        f[6] = 0xEF000000;
        f[10] = 0xE3001000;  // movw r1, #version
        f[11] = 0xE12FFF1E;  // bx lr
        f[16] = 0xE3000000;  // movw r0, #version (inlined)
        f[17] = 0xE59DF000;  // ldr pc, [sp] (predicted return)
        image.data[i] = kCodeBase + 4 * (i * stride + 5);
    }
    std::atomic<bool> done{false}, failed{false};
    std::array<std::atomic<unsigned>, readers> progress{};
    constexpr unsigned linked = 1, indirect = 2, reused = 4;
    const auto required = linked | indirect | (recycle ? reused : 0);
    std::atomic<unsigned> coverage{0};
    std::array<CpuStats, readers> stats;
    std::barrier start(readers + 1);
    std::vector<std::thread> workers;
    for (unsigned n = 0; n < readers; ++n) {
        workers.emplace_back([&, n] {
            JitCpu cpu(cache);
            start.arrive_and_wait();
            unsigned runs = 0, reported = 0;
            const auto call = [&](unsigned i) {
                auto& s = cpu.State();
                s = {};
                s.regs[15] = kCodeBase + 4 * i * stride;
                s.regs[4] = s.regs[15] + 40;
                s.regs[13] = kDataBase + 4 * i;
                const auto version = versions[i].load(std::memory_order_acquire);
                const auto result = cpu.Run(64);
                if (result.reason != StopReason::SupervisorCall || result.executed != 8 || s.regs[0] < version ||
                    s.regs[1] < version || s.regs[0] > changes || s.regs[1] > changes)
                    failed = true;
            };
            while (!done.load(std::memory_order_acquire)) {
                call((runs + n) % functions);
                if (++runs % functions == 0) {
                    const auto& s = cpu.Stats();
                    const auto seen =
                        (s.link_exits ? linked : 0) | (s.indirect_misses ? indirect : 0) | (s.flushes ? reused : 0);
                    if (seen != reported) {
                        coverage.fetch_or(seen, std::memory_order_relaxed);
                        reported = seen;
                    }
                    progress[n].store(runs, std::memory_order_release);
                }
            }
            for (unsigned i = 0; i < functions; ++i)
                call(i);
            stats[n] = cpu.Stats();
        });
    }
    start.arrive_and_wait();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool timeout = false;
    unsigned calls = 0;
    while (!timeout && (calls < changes || (coverage.load(std::memory_order_relaxed) & required) != required)) {
        for (unsigned i = 0; i < functions; ++i) {
            const auto at = i * stride;
            const auto v = ++calls;
            if (v <= changes) {
                std::atomic_ref(image.code[at + 16]).store(0xE3000000 | v, std::memory_order_relaxed);
                std::atomic_ref(image.code[at + 10]).store(0xE3001000 | v, std::memory_order_relaxed);
            }
            for (unsigned word : {16U, 10U})
                cache.InvalidateCode(GuestAddress{kCodeBase + 4 * (at + word)}, 4);
            if (v <= changes) versions[i].store(v, std::memory_order_release);
        }
        // Readers can get ahead of the writer without ever refilling the cache.
        // Keep invalidating after the last rewrite until the required exits and reuse were observed.
        for (auto& count : progress) {
            while (count.load(std::memory_order_acquire) < calls && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
        }
        timeout = std::chrono::steady_clock::now() >= deadline;
    }
    done.store(true, std::memory_order_release);
    for (auto& worker : workers)
        worker.join();
    Check(!failed, "shared cache returned stale code");
    std::uint64_t flushes = 0, links = 0, misses = 0;
    for (const auto& s : stats) {
        flushes += s.flushes;
        links += s.link_exits;
        misses += s.indirect_misses;
    }
    Check(links, "missing shared link exits");
    Check(misses, "missing shared indirect misses");
    Check(!recycle || flushes, "missing shared region reuse");
    Check(!timeout, "concurrent rewrite deadline exceeded");
    Report("JIT concurrent rewrite passed, " + std::to_string(flushes) + " regions reused");
}

void ConcurrentMapping() {
    Image image;
    auto code = AllocateCode(16384);
    JitCache cache(image.memory, *code);
    JitCpu warm(cache);
    image.code = {0xE3A00001, 0xEF000000};
    warm.State().regs[15] = kCodeBase;
    Check(warm.Run(10).executed == 2, "mapping warmup");
    image.data[0] = 0xE3A00002;
    image.data[1] = 0xEF000000;
    Check(image.memory.Map(GuestAddress{kCodeBase}, image.data.data(), 4096, Permission::Read | Permission::Execute),
          "remap code");
    std::barrier start(4);
    std::atomic<std::uint64_t> valid{0}, resets{0};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 4; ++i) {
        workers.emplace_back([&] {
            JitCpu cpu(cache);
            cpu.State().regs[15] = kCodeBase;
            start.arrive_and_wait();
            if (cpu.Run(10).executed == 2 && cpu.State().regs[0] == 2) ++valid;
            resets += cpu.Stats().flushes;
        });
    }
    for (auto& worker : workers)
        worker.join();
    Check(valid == 4 && resets == 1, "concurrent generation change");
}

void Exhaustion() {
    Image image;
    // A trailing byte cannot hold a patch field. Recycling must leave it untouched.
    auto code = AllocateCode(1025);
    constexpr auto sentinel = std::byte{0xA5};
    code->BeginWrite();
    code->WriteAddress()[1024] = sentinel;
    code->EndWrite(1024, 1);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    image.code.fill(0xE2800001);  // add r0, r0, #1
    image.code.back() = 0xEF000000;
    cpu.State().regs[15] = kCodeBase;
    const auto result = cpu.Run(2048);
    Check(result.reason == StopReason::SupervisorCall && result.executed == 1024 && cpu.State().regs[0] == 1023 &&
              cpu.Stats().flushes > 0,
          "cache exhaustion");
    Check(code->ExecuteAddress()[1024] == sentinel, "wrote past aligned code region");
}

}  // namespace
}  // namespace fastarm::test

int main(int argc, char** argv) {
    fastarm::test::ConcurrentRewrite(8 << 20, false);
    fastarm::test::ConcurrentRewrite(8192, true);
    if (argc == 2 && std::string(argv[1]) == "--concurrent") return 0;
    fastarm::test::ConcurrentMapping();
    fastarm::test::RangeAndCallbacks();
    const unsigned rounds = argc > 1 ? std::stoul(argv[1]) : 128;
    const unsigned seed = argc > 2 ? std::stoul(argv[2]) : 1;
    fastarm::test::Check(argc <= 3 && rounds, "usage: fastarm_jit_tests [rounds [first_seed]]");
    fastarm::test::ShiftAndCarry();
    fastarm::test::WrappedAddress();
    fastarm::test::WordSequence();
    fastarm::test::SharedPageChecks();
    fastarm::test::ChangeDirectBase();
    fastarm::test::MultipleTransfers();
    fastarm::test::PredictedReturn();
    fastarm::test::Report("JIT multiple transfers and predicted returns passed");
    fastarm::test::FloatingEnvironment();
    fastarm::test::ScalarVfp();
    fastarm::test::VfpResume();
    fastarm::test::ConversionFaultFlags();
    fastarm::test::VfpTransfers();
    fastarm::test::Report("JIT VFP environment and slow resume passed");
    fastarm::test::NeonInstructions();
    fastarm::test::MixedSimd();
    fastarm::test::SimdStatus();
    fastarm::test::NeonFloatEdges();
    fastarm::test::ConcurrentExclusive(false);
    fastarm::test::ConcurrentExclusive(true);
    fastarm::test::ExclusiveReservation();
    fastarm::test::ExclusiveCallbacks();
    fastarm::test::Report("JIT NEON, mixed FP modes and shared exclusives passed");
    fastarm::test::SingleInstructions(rounds, seed);
    fastarm::test::Differential(false);
    fastarm::test::Differential(true);
    fastarm::test::SharedBranchTarget();
    fastarm::test::SupervisorAndInvalidation();
    fastarm::test::Exhaustion();
    fastarm::test::Report("JIT SVC, shared cache, invalidation and exhaustion passed");
}
