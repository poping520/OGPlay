// Opt-in check of the reference interpreter against Dynarmic, the only independent implementation at hand.
// Built only when FASTARM_DYNARMIC_BUILD names an OGPlay build tree that already contains Dynarmic.

#include "fastarm/cpu.h"
#include "random_program.h"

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
        jit.ClearCache();
        jit.Regs() = program.registers;
        jit.SetCpsr(program.cpsr);
        oracle.ticks = 200000;
        oracle.stopped = false;
        oracle.refused = false;
    };
    const auto same_state = [&] {
        const auto& expected = jit.Regs();
        const auto& actual = cpu.State().regs;
        return std::equal(actual.begin(), actual.end(), expected.begin()) &&
               ((jit.Cpsr() ^ cpu.State().cpsr) & 0xFE0FFC20) == 0 &&  // NZCVQ, GE, IT, T
               std::memcmp(oracle.data.data(), data, kDataSize) == 0;
    };
    const auto report_state = [&] {
        Report("  cpsr " + Hex(jit.Cpsr()) + " / " + Hex(cpu.State().cpsr));
        for (unsigned i = 0; i < 16; ++i) {
            if (jit.Regs()[i] != cpu.State().regs[i])
                Report("  r" + std::to_string(i) + " " + Hex(jit.Regs()[i]) + " / " + Hex(cpu.State().regs[i]));
        }
    };

    int mismatches = 0;
    for (const bool thumb : {false, true}) {
        std::uint64_t compared = 0;
        std::uint64_t instructions = 0;
        std::uint64_t unpredictable = 0;
        for (std::uint64_t seed = 1; seed <= programs && mismatches < 5; ++seed) {
            const test::Program program = test::MakeProgram(seed, thumb);
            start(program, seed);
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
        Report(std::string(thumb ? "thumb" : "a32") + ": compared " + std::to_string(compared) + " of " +
               std::to_string(programs) + " programs (" + std::to_string(unpredictable) + " unpredictable), " +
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
    if (argc > 3) {
        for (const auto& [form, count] : refused)
            Report("  " + form + " x" + std::to_string(count));
    }
    return mismatches == 0 ? 0 : 1;
}
