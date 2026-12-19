// Opt-in check of the reference interpreter against Dynarmic, the only independent A32 implementation at hand.
// Built only when FASTARM_DYNARMIC_BUILD names an OGPlay build tree that already contains Dynarmic.

#include "fastarm/cpu.h"
#include "random_program.h"

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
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

    void InterpreterFallback(std::uint32_t, std::size_t) override { Stop(); }

    void CallSVC(std::uint32_t) override { Stop(); }

    void ExceptionRaised(std::uint32_t, Dynarmic::A32::Exception) override { Stop(); }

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
    Dynarmic::A32::Jit* jit = nullptr;
};

std::string Hex(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%08x", value);
    return buffer;
}

void Report(const std::string& message) {
    std::fputs((message + "\n").c_str(), stdout);
}

}  // namespace

int main(int argc, char** argv) {
    const std::uint64_t programs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20000;
    AddressSpace memory;
    auto* code = static_cast<std::uint8_t*>(std::aligned_alloc(4096, kCodeSize));
    auto* data = static_cast<std::uint8_t*>(std::aligned_alloc(4096, kDataSize));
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

    std::uint64_t compared = 0;
    std::uint64_t instructions = 0;
    int mismatches = 0;
    for (std::uint64_t seed = 1; seed <= programs && mismatches < 5; ++seed) {
        const test::RandomProgram program(seed);
        std::memset(code, 0, kCodeSize);
        std::memcpy(code, program.Words().data(), program.Words().size() * 4);
        for (std::uint32_t i = 0; i < kDataSize; ++i)
            data[i] = static_cast<std::uint8_t>(i * 7 + seed);
        std::memcpy(oracle.code.data(), code, kCodeSize);
        std::memcpy(oracle.data.data(), data, kDataSize);
        cpu.State().regs = program.registers;
        cpu.State().cpsr = program.flags | 0x10;
        const RunResult result = cpu.Run(100000);
        if (result.reason != StopReason::SupervisorCall) continue;

        jit.ClearCache();
        jit.Regs() = program.registers;
        jit.SetCpsr(program.flags | 0x10);
        oracle.ticks = 200000;
        oracle.stopped = false;
        while (!oracle.stopped && oracle.ticks > 0)
            jit.Run();
        ++compared;
        instructions += result.executed;
        const auto& expected = jit.Regs();
        const auto& actual = cpu.State().regs;
        const bool same = oracle.stopped && std::equal(actual.begin(), actual.end(), expected.begin()) &&
                          ((jit.Cpsr() ^ cpu.State().cpsr) & 0xF80F0000) == 0 &&  // NZCVQ, GE
                          std::memcmp(oracle.data.data(), data, kDataSize) == 0;
        if (same) continue;
        ++mismatches;
        Report("MISMATCH seed " + std::to_string(seed) + " cpsr " + Hex(jit.Cpsr()) + " / " + Hex(cpu.State().cpsr));
        for (unsigned i = 0; i < 16; ++i) {
            if (expected[i] != actual[i])
                Report("  r" + std::to_string(i) + " " + Hex(expected[i]) + " / " + Hex(actual[i]));
        }
        for (std::size_t i = 0; i < program.Words().size(); ++i) {
            Report("  " + Hex(kCodeBase + static_cast<std::uint32_t>(i) * 4) + " " + Hex(program.Words()[i]));
        }
    }
    Report("compared " + std::to_string(compared) + " of " + std::to_string(programs) + " programs, " +
           std::to_string(instructions) + " instructions, " + std::to_string(mismatches) + " mismatches");
    return mismatches == 0 && compared > 0 ? 0 : 1;
}
