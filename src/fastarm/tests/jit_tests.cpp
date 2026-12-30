#include "code_memory.h"
#include "random_program.h"

#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>

namespace fastarm::test {
namespace {

void Report(const std::string& message) {
    std::fputs((message + "\n").c_str(), stdout);
    std::fflush(stdout);
}

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Image {
    AddressSpace memory;
    alignas(4096) std::array<std::uint32_t, 1024> code{};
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

void Differential() {
    Image a, b;
    auto code = AllocateCode(1 << 20);
    JitCache cache(b.memory, *code);
    JitCpu jit(cache);
    Cpu reference(a.memory, nullptr, {.backend = Backend::Reference});
    unsigned faults = 0;
    constexpr unsigned programs = 2000;
    for (bool thumb : {false, true}) {
        for (unsigned seed = 1; seed <= programs; ++seed) {
            const auto program = MakeProgram(seed, thumb);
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
            // As in the interpreter differential, bound execution even if guest control flow loops forever.
            for (unsigned part = 0; part < 40; ++part) {
                const auto budget = part % 10 == 9  ? 10000
                                    : part % 3 == 0 ? 1 + random.Below(16)
                                                    : 65 + random.Below(256);
                const auto pc = jit.State().regs[15];
                const auto expected = reference.Run(budget);
                const auto result = jit.Run(budget);
                if (!Same(expected, result) || reference.State().regs != jit.State().regs ||
                    reference.State().cpsr != jit.State().cpsr || a.data != b.data) {
                    std::ostringstream text;
                    text << (thumb ? "Thumb" : "A32") << " seed " << seed << " part " << part << " budget " << budget
                         << " retired " << expected.executed << "/" << result.executed << std::hex << " pc " << pc
                         << " cpsr " << reference.State().cpsr << "/" << jit.State().cpsr << '\n';
                    for (int i = 0; i < 16; ++i)
                        if (reference.State().regs[i] != jit.State().regs[i])
                            text << "r" << std::dec << i << std::hex << " " << reference.State().regs[i] << "/"
                                 << jit.State().regs[i] << '\n';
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
    Report(std::to_string(programs) + " A32 + " + std::to_string(programs) + " Thumb programs, " +
           std::to_string(faults) + " memory faults, 0 differences");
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

int main() {
    fastarm::test::Differential();
    fastarm::test::SupervisorAndInvalidation();
    fastarm::test::Exhaustion();
    fastarm::test::Report("JIT SVC, shared cache, invalidation and exhaustion passed");
}
