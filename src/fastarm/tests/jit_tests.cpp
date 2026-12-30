#include "code_memory.h"
#include "random_program.h"

#include <cstdio>
#include <cstring>
#include <random>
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
    constexpr unsigned slots = 1024;
    Image<slots * 4> a, b;
    auto code = AllocateCode(4 << 20);
    JitCache cache(b.memory, *code);
    JitCpu jit(cache);
    Cpu reference(a.memory, nullptr, {.backend = Backend::Reference});
    for (unsigned round = 0; round < rounds; ++round) {
        std::mt19937 random(first_seed + round);
        const bool thumb = round & 1;
        std::array<std::uint32_t, slots> raw;
        for (unsigned i = 0; i < slots; ++i)
            raw[i] = MakeSlot(random, thumb, &a.code[4 * i]);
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
                reference.State() = jit.State() = state;
                for (unsigned j = 0; j < 8; ++j) {
                    const auto at = random() % a.data.size();
                    a.data[at] = b.data[at] = random();
                }
                const auto expected = reference.Run(100);
                const auto result = jit.Run(100);
                if (Same(expected, result) && reference.State().regs == jit.State().regs &&
                    reference.State().cpsr == jit.State().cpsr && a.data == b.data)
                    continue;
                std::ostringstream text;
                text << (thumb ? "Thumb" : "A32") << " seed " << first_seed + round << " slot " << i << " rep " << rep
                     << " retired " << expected.executed << "/" << result.executed << std::hex << " raw " << raw[i]
                     << " cpsr " << state.cpsr << " -> " << reference.State().cpsr << "/" << jit.State().cpsr;
                for (unsigned g = 0; g < 16; ++g)
                    if (reference.State().regs[g] != jit.State().regs[g])
                        text << " r" << std::dec << g << std::hex << " " << state.regs[g] << " -> "
                             << reference.State().regs[g] << "/" << jit.State().regs[g];
                Report(text.str());
                throw std::runtime_error("single-instruction mismatch");
            }
        }
    }
    Report(std::to_string(3ULL * slots * rounds) + " single-instruction runs, 0 differences");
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
    const unsigned rounds = argc > 1 ? std::stoul(argv[1]) : 128;
    const unsigned seed = argc > 2 ? std::stoul(argv[2]) : 1;
    fastarm::test::Check(argc <= 3 && rounds, "usage: fastarm_jit_tests [rounds [first_seed]]");
    fastarm::test::MultipleTransfers();
    fastarm::test::PredictedReturn();
    fastarm::test::Report("JIT multiple transfers and predicted returns passed");
    fastarm::test::SingleInstructions(rounds, seed);
    fastarm::test::Differential();
    fastarm::test::SupervisorAndInvalidation();
    fastarm::test::Exhaustion();
    fastarm::test::Report("JIT SVC, shared cache, invalidation and exhaustion passed");
}
