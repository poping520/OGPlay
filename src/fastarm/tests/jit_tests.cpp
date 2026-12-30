#include "code_memory.h"
#include "random_program.h"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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
    AddressSpace memory;
    alignas(4096) std::array<std::uint32_t, CodeWords> code{};
    alignas(4096) std::array<std::uint32_t, kDataSize / 4> data{};

    Image() {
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
            cpu->Vfp().regs[2] = 1;
            value = 42;
            return true;
        }

        SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t imm) override {
            Check(Fpcr() == control && Fpsr() == status, "host environment in SVC");
            if (!imm) return SupervisorAction::Stop;
            Check(cpu->Vfp().fpscr == 0x01000080 && cpu->Vfp().regs[6] == 0, "memory hook mode change");
            cpu->Vfp().fpscr = 0;
            return SupervisorAction::Continue;
        }
    } hooks;

    JitCpu cpu(cache, &hooks);
    hooks.cpu = &cpu;
    image.code = {0xEE810A02,              // vdiv s0, s2, s4
                  0xEEB50A40,              // vcmp s0, #0
                  0xE5940000,              // ldr r0, [r4] (hook)
                  0xEE313A02,              // vadd s6, s2, s4
                  0xEF000001, 0xEE314A02,  // vadd s8, s2, s4
                  0xEF000000};
    cpu.State().regs[15] = kCodeBase;
    cpu.Vfp().regs[2] = 0x3F800000;
    cpu.Vfp().fpscr = 0x00800000;
    const auto result = cpu.Run(100);
    Check(result.reason == StopReason::SupervisorCall && result.executed == 7 && cpu.State().regs[0] == 42 &&
              cpu.Vfp().regs[8] == 1 && cpu.Vfp().fpscr == 0 && cpu.Stats().slow_executions == 3,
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
    std::atomic<unsigned> valid{0}, resets{0};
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
    auto code = AllocateCode(1024);
    JitCache cache(image.memory, *code);
    JitCpu cpu(cache);
    image.code.fill(0xE2800001);  // add r0, r0, #1
    image.code.back() = 0xEF000000;
    cpu.State().regs[15] = kCodeBase;
    const auto result = cpu.Run(2048);
    Check(result.reason == StopReason::SupervisorCall && result.executed == 1024 && cpu.State().regs[0] == 1023 &&
              cpu.Stats().flushes > 0,
          "cache exhaustion");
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
    fastarm::test::MultipleTransfers();
    fastarm::test::PredictedReturn();
    fastarm::test::Report("JIT multiple transfers and predicted returns passed");
    fastarm::test::FloatingEnvironment();
    fastarm::test::VfpResume();
    fastarm::test::ConversionFaultFlags();
    fastarm::test::VfpTransfers();
    fastarm::test::Report("JIT VFP environment and slow resume passed");
    fastarm::test::SingleInstructions(rounds, seed);
    fastarm::test::Differential(false);
    fastarm::test::Differential(true);
    fastarm::test::SupervisorAndInvalidation();
    fastarm::test::Exhaustion();
    fastarm::test::Report("JIT SVC, shared cache, invalidation and exhaustion passed");
}
