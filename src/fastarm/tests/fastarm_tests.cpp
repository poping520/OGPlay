#include "fastarm/cpu.h"
#include "kernels.h"
#include "random_program.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>

#if FASTARM_HAS_ARM64_KERNEL
extern "C" const std::uint32_t fastarm_arm64_families[][2];
#endif

using namespace fastarm;
using fastarm::test::kCodeBase;
using fastarm::test::kDataBase;
using fastarm::test::kDataSize;

namespace {

constexpr Backend kKernels[] = {Backend::ComputedGoto, Backend::TailCall, Backend::Arm64Threaded};
int failures = 0;

void Report(const std::string& message) {
    std::fputs((message + "\n").c_str(), stdout);
}

void Check(bool condition, const std::string& what) {
    if (condition) return;
    ++failures;
    Report("FAIL " + what);
}

std::string Hex(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%08x", value);
    return buffer;
}

constexpr std::size_t kCodeSize = 0x4000;

struct Pages {
    explicit Pages(std::size_t size)
        : data(static_cast<std::uint8_t*>(std::aligned_alloc(AddressSpace::kPageSize, size))), size(size) {
        std::memset(data, 0, size);
    }

    ~Pages() { std::free(data); }

    Pages(const Pages&) = delete;
    Pages& operator=(const Pages&) = delete;

    std::uint8_t* data;
    std::size_t size;
};

struct Machine {
    explicit Machine(Backend backend, Host* host = nullptr) : cpu(memory, host, {.backend = backend}) {
        Check(memory.Map(GuestAddress{kCodeBase}, code.data, code.size,
                         Permission::Read | Permission::Write | Permission::Execute),
              "map code");
        // Two separately allocated halves: the host pages of the middle boundary are not contiguous.
        Check(memory.Map(GuestAddress{kDataBase}, low.data, low.size, Permission::Read | Permission::Write), "map low");
        Check(memory.Map(GuestAddress{kDataBase + kDataSize / 2}, high.data, high.size,
                         Permission::Read | Permission::Write),
              "map high");
        cpu.State().regs[13] = kDataBase + kDataSize - 0x100;
        cpu.State().regs[15] = kCodeBase;
    }

    template <typename Unit>
    void Load(const std::vector<Unit>& units) {
        std::memcpy(code.data, units.data(), units.size() * sizeof(Unit));
        cpu.InvalidateCode(GuestAddress{kCodeBase}, code.size);
    }

    void Load(std::initializer_list<std::uint32_t> words) { Load(std::vector<std::uint32_t>(words)); }

    void LoadThumb(std::initializer_list<std::uint16_t> halves) {
        Load(std::vector<std::uint16_t>(halves));
        cpu.State().regs[15] = kCodeBase;
        cpu.State().cpsr = 0x30;
    }

    AddressSpace memory;
    Pages code{kCodeSize};
    Pages low{kDataSize / 2};
    Pages high{kDataSize / 2};
    Cpu cpu;
};

bool SameResult(const RunResult& a, const RunResult& b) {
    return a.reason == b.reason && a.executed == b.executed &&
           (a.reason != StopReason::MemoryFault ||
            (a.fault_address == b.fault_address && a.fault_access == b.fault_access)) &&
           a.svc_immediate == b.svc_immediate;
}

// Every kernel must match the reference interpreter in registers, flags, memory, stop and retired count,
// including when the budget splits the program at arbitrary points.
void DifferentialTest(std::uint64_t programs, bool thumb) {
    Machine reference(Backend::Reference);
    std::uint64_t executed = 0;
    std::uint64_t faults = 0;
    std::uint64_t promotions = 0;
    for (const Backend backend : kKernels) {
        if (!IsBackendAvailable(backend)) continue;
        Machine kernel(backend);
        for (std::uint64_t seed = 1; seed <= programs && failures < 5; ++seed) {
            const test::Program program = test::MakeProgram(seed, thumb);
            test::Random random(seed + 77);
            for (Machine* machine : {&reference, &kernel}) {
                machine->Load(program.code);
                for (std::size_t i = 0; i < machine->low.size; ++i) {
                    machine->low.data[i] = static_cast<std::uint8_t>(i * 7 + seed);
                    machine->high.data[i] = static_cast<std::uint8_t>(i * 13 + seed);
                }
                machine->cpu.State().regs = program.registers;
                machine->cpu.State().cpsr = program.cpsr;
            }
            for (int round = 0; round < 40; ++round) {
                const std::uint64_t budget = random.Below(4) == 0 ? 1 + random.Below(200) : 100000;
                const RunResult expected = reference.cpu.Run(budget);
                const RunResult actual = kernel.cpu.Run(budget);
                executed += actual.executed;
                const CpuState& a = reference.cpu.State();
                const CpuState& b = kernel.cpu.State();
                const bool same = SameResult(expected, actual) && a.regs == b.regs && a.cpsr == b.cpsr &&
                                  std::memcmp(reference.low.data, kernel.low.data, kernel.low.size) == 0 &&
                                  std::memcmp(reference.high.data, kernel.high.data, kernel.high.size) == 0;

                if (!same) {
                    Check(false, std::string(BackendName(backend)) + " seed " + std::to_string(seed) + " executed " +
                                     std::to_string(expected.executed) + "/" + std::to_string(actual.executed) +
                                     " reason " + std::to_string(static_cast<int>(expected.reason)) + "/" +
                                     std::to_string(static_cast<int>(actual.reason)) + " cpsr " + Hex(a.cpsr) + "/" +
                                     Hex(b.cpsr));
                    for (unsigned i = 0; i < 16; ++i) {
                        if (a.regs[i] != b.regs[i]) {
                            Report("  r" + std::to_string(i) + " " + Hex(a.regs[i]) + " / " + Hex(b.regs[i]));
                        }
                    }
                    for (std::size_t i = 0; i < program.code.size(); ++i) {
                        Report("  " + Hex(kCodeBase + static_cast<std::uint32_t>(i) * 2) + " " + Hex(program.code[i]));
                    }
                    break;
                }
                if (expected.reason != StopReason::BudgetExhausted) {
                    faults += expected.reason == StopReason::MemoryFault ? 1 : 0;
                    break;
                }
            }
        }
        promotions += kernel.cpu.Stats().promotions;
    }
    Check(promotions != 0 || !IsBackendAvailable(Backend::Arm64Threaded), "differential test without promotions");
    Report(std::string("differential ") + (thumb ? "thumb: " : "a32: ") + std::to_string(executed) + " instructions, " +
           std::to_string(faults) + " faults, " + std::to_string(promotions) + " promotions");
}

class RecordingHost : public Host {
public:
    SupervisorAction OnSupervisorCall(CpuState& state, std::uint32_t immediate) override {
        calls += 1;
        if (immediate == 1) {
            state.regs[0] += 100;
            return SupervisorAction::Continue;
        }
        if (immediate == 2) {                       // patch the instruction after the SVC, then publish it
            const std::uint32_t word = 0xE3A01007;  // mov r1, #7
            std::memcpy(code + (state.regs[15] - kCodeBase), &word, 4);
            cpu->InvalidateCode(GuestAddress{state.regs[15]}, 4);
            return SupervisorAction::Continue;
        }
        return SupervisorAction::Stop;
    }

    bool ReadMemory(GuestAddress address, std::uint32_t, std::uint32_t& value) override {
        if (Value(address) != 0x40000000) return false;
        value = 0xCAFE;
        return true;
    }

    bool WriteMemory(GuestAddress address, std::uint32_t, std::uint32_t value) override {
        if (Value(address) != 0x40000000) return false;
        written = value;
        return true;
    }

    int calls = 0;
    std::uint32_t written = 0;
    std::uint8_t* code = nullptr;
    Cpu* cpu = nullptr;
};

// The encoder computes handler addresses, which only works when all handlers of a family have the same size.
void FamilyTest() {
#if FASTARM_HAS_ARM64_KERNEL
    for (std::size_t id = 0; id < kOpArity.size(); ++id) {
        const std::uint32_t size = fastarm_arm64_families[id][1];
        Check(size != 0 && size % (16U << (4 * kOpArity[id])) == 0, "handler family " + std::to_string(id));
    }
#endif
}

void ContractTests(Backend backend) {
    const std::string name = BackendName(backend);
    {  // hooks, device memory, code patching from a hook
        RecordingHost host;
        Machine machine(backend, &host);
        host.code = machine.code.data;
        host.cpu = &machine.cpu;
        machine.Load({
            0xEF000001,  // svc #1
            0xE3A02101,  // mov r2, #0x40000000
            0xE5923000,  // ldr r3, [r2]
            0xE5820000,  // str r0, [r2]
            0xEF000002,  // svc #2
            0xE3A01001,  // mov r1, #1 (patched to #7)
            0xEF000003,  // svc #3
        });
        machine.cpu.State().regs[0] = 5;
        const RunResult result = machine.cpu.Run(1000);
        const auto& regs = machine.cpu.State().regs;
        Check(result.reason == StopReason::SupervisorCall && result.svc_immediate == 3 && result.executed == 7,
              name + " svc stop");
        Check(regs[0] == 105 && regs[1] == 7 && regs[3] == 0xCAFE && host.written == 105 && host.calls == 3,
              name + " host hooks");
        Check(regs[15] == kCodeBase + 28, name + " pc after svc");
    }
    {  // stop reasons
        Machine machine(backend);
        machine.Load({0xE3A00001, 0xEE000000});  // mov r0, #1; cdp
        RunResult result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::UnsupportedInstruction && result.executed == 1 &&
                  machine.cpu.State().regs[15] == kCodeBase + 4,
              name + " unsupported");
        machine.Load({0xE3A00003, 0xE12FFF10});  // mov r0, #3; bx r0
        machine.cpu.State().regs[15] = kCodeBase;
        result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::FetchFault && machine.cpu.State().regs[15] == 2 &&
                  machine.cpu.State().cpsr == 0x30,
              name + " bx to unmapped thumb");
        machine.cpu.State().cpsr = 0x10;
        machine.Load({0xE3A00101, 0xE12FFF10});  // bx to unmapped
        machine.cpu.State().regs[15] = kCodeBase;
        result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::FetchFault && result.executed == 2, name + " fetch fault");
        machine.Load({0xEAFFFFFE});  // b .
        machine.cpu.State().regs[15] = kCodeBase;
        result = machine.cpu.Run(1234567);
        Check(result.reason == StopReason::BudgetExhausted && result.executed == 1234567, name + " exact budget");
        std::thread stopper([&] { machine.cpu.RequestHalt(); });
        result = machine.cpu.Run(~std::uint64_t{0});
        stopper.join();
        Check(result.reason == StopReason::HaltRequested, name + " halt");
    }
    {  // encodings outside the random programs

        struct Case {
            const char* what;
            std::vector<std::uint32_t> words;
            StopReason reason;
            std::uint32_t pc;  // offset of the final pc
            unsigned reg;
            std::uint32_t value;
            std::uint32_t cpsr = 0x10;  // before
        };

        const Case cases[] = {
            {"msr APSR_g",
             {0xE3A0080A, 0xE124F000, 0xE10F1000, 0xEF000000},
             StopReason::SupervisorCall,
             16,
             1,
             0x000A0010},
            {"msr APSR_nzcvqg #", {0xE32CF4F8, 0xE10F1000, 0xEF000000}, StopReason::SupervisorCall, 12, 1, 0xF8000010},
            {"msr CPSR_x, big-endian", {0xE3A00C02, 0xE122F000}, StopReason::UnsupportedInstruction, 4, 0, 0x200},
            {"hints, barriers, preloads",
             {0xE320F000, 0xE320F003, 0xF57FF05F, 0xF57FF04F, 0xF57FF06F, 0xF5D1F000, 0xF7D1F002, 0xF4D1F000,
              0xF1010000, 0xE3A00009, 0xEF000000},
             StopReason::SupervisorCall,
             44,
             0,
             9},
            {"setend be", {0xF1010200}, StopReason::UnsupportedInstruction, 0, 0, 0},
            {"bkpt", {0xE3A00001, 0xE1212374}, StopReason::Breakpoint, 4, 0, 1},
            {"udf", {0xE7F000F0}, StopReason::UnsupportedInstruction, 0, 0, 0},
            {"blx label", {0xFA000001, 0, 0, 0xDF00DF00}, StopReason::SupervisorCall, 14, 14, kCodeBase + 4},
            {"blx label, halfword", {0xFB000001, 0, 0, 0xDF00DF00}, StopReason::SupervisorCall, 16, 14, kCodeBase + 4},
            {"blx label, mov pc lr",
             {0xFA000002, 0xEF00DF2A, 0, 0, 0x46F7},
             StopReason::SupervisorCall,
             6,
             14,
             kCodeBase + 4},
            {"blx label, bx lr",
             {0xFA000002, 0xEF00DF2A, 0, 0, 0x4770},
             StopReason::SupervisorCall,
             8,
             14,
             kCodeBase + 4},
            {"blx label, guarded mov pc lr",  // mov r3, lr; mov lr, r3; mov pc, lr
             {0xFA000002, 0xEF00DF2A, 0, 0, 0x469E4673, 0x46F7},
             StopReason::SupervisorCall,
             6,
             14,
             kCodeBase + 4},
            // mov r1, #0xA0000000; mov r2, #0; cmp r0, #0; ldr r3, [r1, r2, rrx]; cmp r0, #1; svc
            {"carry into the address",
             {0xE3A0120A, 0xE3A02000, 0xE3500000, 0xE7913062, 0xE3500001, 0xEF000000},
             StopReason::SupervisorCall,
             24,
             1,
             kDataBase + 0x80000000},
            {"bxj", {0xE28F0000, 0xE12FFF20, 0xEF000000}, StopReason::SupervisorCall, 12, 0, kCodeBase + 8},
            {"str pc", {0xE58DF000, 0xE59D1000, 0xEF000000}, StopReason::SupervisorCall, 12, 1, kCodeBase + 8},
            {"stm with pc", {0xE92D8001, 0xE59D1004, 0xEF000000}, StopReason::SupervisorCall, 12, 1, kCodeBase + 8},
            {"strt, ldrt",
             {0xE3A00007, 0xE1A0200D, 0xE4A20004, 0xE4321000, 0xE5321004, 0xEF000000},
             StopReason::SupervisorCall,
             24,
             1,
             7},
            {"ldrsbt",
             {0xE3E00001, 0xE1A0200D, 0xE5C20000, 0xE0F210D1, 0xEF000000},
             StopReason::SupervisorCall,
             20,
             1,
             0xFFFFFFFE},
            {"sdiv: the virtual CPU has no divider", {0xE710F110}, StopReason::UnsupportedInstruction, 0, 0, 0},
            {"swp", {0xE1020091}, StopReason::UnsupportedInstruction, 0, 0, 0},
            {"ldrex", {0xE19D0F9F}, StopReason::UnsupportedInstruction, 0, 0, 0},
            {"mrc", {0xEE1D0F70}, StopReason::UnsupportedInstruction, 0, 0, 0},
            {"subs pc, lr", {0xE25EF004}, StopReason::UnsupportedInstruction, 0, 0, 0},
            // Thumb, two halves per word, the first one in the lower bits.
            {"t hints, barriers, preloads",
             {0xBF00BF10, 0x8F5FF3BF, 0x8F4FF3BF, 0x8F6FF3BF, 0xF010F891, 0xF002F811, 0x8000F3AF, 0x2009B650, 0xDF00},
             StopReason::SupervisorCall,
             34,
             0,
             9,
             0x30},
            {"t setend be", {0xB658}, StopReason::UnsupportedInstruction, 0, 0, 0, 0x30},
            {"t bkpt", {0xBE122012}, StopReason::Breakpoint, 2, 0, 0x12, 0x30},
            {"t udf", {0xDE00}, StopReason::UnsupportedInstruction, 0, 0, 0, 0x30},
            {"t udf.w", {0xA000F7F0}, StopReason::UnsupportedInstruction, 0, 0, 0, 0x30},
            {"t sdiv", {0xF0F1FB90}, StopReason::UnsupportedInstruction, 0, 0, 0, 0x30},
            {"t ldrex", {0x0F00E85D}, StopReason::UnsupportedInstruction, 0, 0, 0, 0x30},
            {"t mrc", {0x0F70EE1D}, StopReason::UnsupportedInstruction, 0, 0, 0, 0x30},
            {"t bx pc", {0xBF004778, 0xE28F0000, 0xEF000000}, StopReason::SupervisorCall, 12, 0, kCodeBase + 12, 0x30},
            {"t add pc, r0", {0x44872004, 0, 0xDF000000}, StopReason::SupervisorCall, 12, 0, 4, 0x30},
            {"t bxj", {0xF3C0A001, 0x8F00, 0xEF000000}, StopReason::SupervisorCall, 12, 0, kCodeBase + 8, 0x30},
            {"t mov pc, even address",
             {0xA001BF00, 0x4687, 0xDF00},
             StopReason::SupervisorCall,
             10,
             0,
             kCodeBase + 8,
             0x30},
        };
        for (const Case& test : cases) {
            Machine machine(backend);
            machine.Load(test.words);
            machine.cpu.State().cpsr = test.cpsr;
            const RunResult result = machine.cpu.Run(1000);
            Check(result.reason == test.reason && machine.cpu.State().regs[15] == kCodeBase + test.pc &&
                      machine.cpu.State().regs[test.reg] == test.value,
                  name + " " + test.what + ": reason " + std::to_string(static_cast<int>(result.reason)) + " pc " +
                      Hex(machine.cpu.State().regs[15]) + " r" + std::to_string(test.reg) + " " +
                      Hex(machine.cpu.State().regs[test.reg]));
        }
    }
    {  // stops inside an IT block: the state has to say where in the block, and the rest must still be conditional
        constexpr std::uint32_t kIt = 0x0600FC00;
        Machine machine(backend);
        auto& state = machine.cpu.State();
        // cmp r0, #0; ittee eq; svceq #1; moveq r1, #1; movne r1, #2; movne r2, #3; svc #0
        machine.LoadThumb({0x2800, 0xBF07, 0xDF01, 0x2101, 0x2102, 0x2203, 0xDF00});
        state.regs[0] = state.regs[1] = state.regs[2] = 0;
        RunResult result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::SupervisorCall && result.svc_immediate == 1 && result.executed == 3 &&
                  state.regs[15] == kCodeBase + 6 && (state.cpsr & kIt) == (0x0CU << 8 | 2U << 25),
              name + " svc in IT block " + Hex(state.cpsr));
        result = machine.cpu.Run(1000);
        Check(result.executed == 4 && result.svc_immediate == 0 && state.regs[1] == 1 && state.regs[2] == 0 &&
                  (state.cpsr & kIt) == 0,
              name + " resume in IT block");
        // movs r3, #0; itt eq; ldreq r1, [r2]; moveq r1, #1; svc #0
        machine.LoadThumb({0x2300, 0xBF04, 0x6811, 0x2101, 0xDF00});
        state.regs[1] = 7;
        state.regs[2] = 0x40000000;
        result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::MemoryFault && result.executed == 2 && state.regs[1] == 7 &&
                  state.regs[15] == kCodeBase + 4 && (state.cpsr & kIt) == (0x04U << 8) &&
                  Value(result.fault_address) == 0x40000000,
              name + " fault in IT block " + Hex(state.cpsr));
        state.regs[2] = kDataBase;
        result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::SupervisorCall && result.executed == 3 && state.regs[1] == 1,
              name + " retry in IT block");
        for (std::uint64_t budget = 1; budget < 9; ++budget) {  // every split of the first program
            machine.LoadThumb({0x2800, 0xBF07, 0xBF00, 0x2101, 0x2102, 0x2203, 0x2104, 0xDF00});
            state.regs[0] = 1;
            state.regs[1] = state.regs[2] = 0;
            std::uint64_t executed = 0;
            for (int i = 0; i < 100; ++i) {
                result = machine.cpu.Run(budget);
                executed += result.executed;
                if (result.reason != StopReason::BudgetExhausted) break;
            }
            Check(result.reason == StopReason::SupervisorCall && executed == 8 && state.regs[1] == 4 &&
                      state.regs[2] == 3,
                  name + " budget " + std::to_string(budget) + " in IT block");
        }
    }
    {  // a 32-bit instruction over a page boundary, with and without its second half
        Machine machine(backend);
        auto& state = machine.cpu.State();
        Pages pages(0x2000);
        constexpr std::uint32_t kPage = 0x30000000;
        const std::uint16_t code[] = {0x2101, 0xBF08, 0xF04F, 0x0205, 0xDF00};  // movs; it eq; mov.w r2, #5; svc
        std::memcpy(pages.data + 0x1000 - 6, code, sizeof(code));
        for (const bool mapped : {false, true}) {
            Check(machine.memory.Map(GuestAddress{kPage}, pages.data, mapped ? 0x2000 : 0x1000,
                                     Permission::Read | Permission::Execute),
                  "map code over page boundary");
            state.regs[2] = 0;
            state.regs[15] = kPage + 0x1000 - 6;
            state.cpsr = 0x40000030;
            const RunResult result = machine.cpu.Run(1000);
            Check(mapped ? result.reason == StopReason::SupervisorCall && result.executed == 4 && state.regs[2] == 0
                         : result.reason == StopReason::FetchFault && result.executed == 2 &&
                               state.regs[15] == kPage + 0x1000 - 2 && (state.cpsr & 0x0600FC00) == 0x08U << 8,
                  name + " instruction over page boundary " + Hex(state.cpsr));
        }
    }
    {  // flags that a trace never computes still show up in a fault
        Machine machine(backend);
        auto& state = machine.cpu.State();
        // adds r0, r0, r1; ldr r3, [r2]; cmp r0, #0; svc
        machine.LoadThumb({0x1840, 0x6813, 0x2800, 0xDF00});
        state.regs[0] = 0x80000000;
        state.regs[1] = 0x80000000;
        state.regs[2] = 0x40000000;
        const RunResult result = machine.cpu.Run(1000);
        Check(result.reason == StopReason::MemoryFault && state.cpsr == 0x70000030 && state.regs[0] == 0,
              name + " flags at fault " + Hex(state.cpsr));
    }
    {  // a load that faults shows the shift before it, whose result it would have replaced

        struct Case {
            std::uint16_t shift;
            std::uint16_t load;
            std::uint32_t step;   // of r2, for every byte of the data
            std::uint32_t first;  // r2
            std::uint32_t cpsr;
        };

        // lsrs r3, r2, #2 or lsls r3, r2, #4; ldrb r3, [r1, r3] or [r3, r1]
        for (const Case& test : {Case{0x0893, 0x5CCB, 4, 0, 0x30}, Case{0x0893, 0x5C5B, 4, 2, 0x20000030},
                                 Case{0x0113, 0x5CCB, 1, 0, 0x30}}) {
            Machine machine(backend);
            auto& state = machine.cpu.State();
            // loop: adds r2, r2, r4; shift; load; cmp r0, #0; bne loop
            machine.LoadThumb({0x1912, test.shift, test.load, 0x2800, 0xD1FA});
            state.regs[0] = 1;
            state.regs[1] = kDataBase;
            state.regs[2] = test.first;
            state.regs[4] = test.step;
            const std::uint32_t rounds = test.step == 4 ? kDataSize : kDataSize / 16;
            const RunResult result = machine.cpu.Run(10'000'000);
            Check(result.reason == StopReason::MemoryFault && result.executed == (rounds - 1) * 5 + 2 &&
                      state.regs[3] == kDataSize && state.regs[15] == kCodeBase + 4 && state.cpsr == test.cpsr &&
                      Value(result.fault_address) == kDataBase + kDataSize &&
                      (backend != Backend::Arm64Threaded || machine.cpu.Stats().promotions != 0),
                  name + " shift before a fault: r3 " + Hex(state.regs[3]) + " cpsr " + Hex(state.cpsr));
        }
    }
    {  // a store over a page boundary is all or nothing, whatever the hooks do with the unmapped part
        RecordingHost hooks;
        for (Host* const host : {static_cast<Host*>(nullptr), static_cast<Host*>(&hooks)}) {
            for (const std::uint32_t store :
                 {0xE8A20003U, 0xE8A20013U, 0xE1C200F0U}) {  // stmia r2!, {r0, r1(, r4)}; strd
                Machine machine(backend, host);
                Pages page(0x4000);
                constexpr std::uint32_t kEnd = 0x40000000;  // the hook accepts only the word here
                Check(machine.memory.Map(GuestAddress{kEnd - 0x4000}, page.data, page.size,
                                         Permission::Read | Permission::Write),
                      "map store page");
                machine.Load({store, 0xEF000003});
                auto& regs = machine.cpu.State().regs;
                regs[0] = 0x11111111;
                regs[1] = 0x22222222;
                regs[2] = kEnd - 4;
                regs[4] = 0x44444444;
                hooks.written = 0;
                const RunResult result = machine.cpu.Run(1000);
                std::uint32_t last = 0;
                std::memcpy(&last, page.data + page.size - 4, 4);
                const bool three = store == 0xE8A20013;
                const bool accepted = host != nullptr && !three;
                const bool ok =
                    accepted
                        ? result.reason == StopReason::SupervisorCall && last == regs[0] && hooks.written == regs[1]
                        : result.reason == StopReason::MemoryFault && last == 0 && regs[2] == kEnd - 4 &&
                              regs[15] == kCodeBase && result.fault_access == AccessType::Write &&
                              Value(result.fault_address) == (host != nullptr ? kEnd + 4 : kEnd);
                Check(ok, name + " store over page end " + Hex(store) + (host != nullptr ? " with hooks" : ""));
            }
        }
    }
    if (backend != Backend::Reference) {  // an embedder that calls a short function again and again
        Machine machine(backend);
        machine.Load({0xE2800001, 0xE2800001, 0xE2800001, 0xE2800001, 0xE12FFF1E, 0xEF000000});  // adds; bx lr; svc
        bool ok = true;
        for (int i = 0; i < 100; ++i) {
            machine.cpu.State().regs[0] = 0;
            machine.cpu.State().regs[14] = kCodeBase + 20;
            machine.cpu.State().regs[15] = kCodeBase;
            const RunResult result = machine.cpu.Run(50000);
            ok = ok && result.reason == StopReason::SupervisorCall && result.executed == 6;
        }
        const CpuStats& stats = machine.cpu.Stats();
        const bool adaptive = backend == Backend::Arm64Threaded;
        Check(ok && stats.traces == (adaptive ? 3 : 2) && stats.promotions == (adaptive ? 1 : 0),
              name + " repeated entry: traces " + std::to_string(stats.traces));
        // Short budgets must neither translate every address they stop at nor starve the review of promoted traces.
        machine.Load({0xE2800001, 0xE2811001, 0xE2822001, 0xE2833001, 0xE2844001, 0xEAFFFFF9});  // adds; b start
        machine.cpu.State().regs[15] = kCodeBase;
        const std::uint64_t before = stats.traces;
        for (int i = 0; i < 400; ++i)
            ok = ok && machine.cpu.Run(50001).reason == StopReason::BudgetExhausted;
        Check(ok && stats.traces - before <= 2 && (!adaptive || stats.demotions >= 2),
              name + " short budgets: traces " + std::to_string(stats.traces - before) + " demotions " +
                  std::to_string(stats.demotions));
    }
    if (backend != Backend::Reference) {  // a fault when the arena is full must not leave stale indirect-branch entries
        AddressSpace memory;
        Pages code(0x4000);
        Check(memory.Map(GuestAddress{kCodeBase}, code.data, code.size, Permission::Read | Permission::Execute),
              "map stale code");
        constexpr std::uint32_t kFirst = 2048;
        constexpr std::uint32_t kSecond = 2052;
        std::vector<std::uint32_t> words(4096, 0xE12FFF10);  // bx r0
        words[kFirst] = 0xE3A0102A;                          // mov r1, #42 ; svc
        words[kSecond] = 0xE3A0102B;                         // mov r1, #43 ; svc
        words[kFirst + 1] = words[kSecond + 1] = 0xEF000000;
        std::memcpy(code.data, words.data(), words.size() * 4);
        const auto run = [](Cpu& cpu, std::uint32_t index, std::uint32_t target) {
            cpu.State() = {};
            cpu.State().regs[0] = target;
            cpu.State().regs[15] = kCodeBase + 4 * index;
            return cpu.Run(1000).reason;
        };
        // Runs `count` different traces that all jump to kFirst, so that its entry sits in the jump cache.
        const auto fill = [&](Cpu& cpu, std::uint32_t count) {
            for (std::uint32_t i = 0; i < count && cpu.Stats().flushes == 0; ++i)
                (void)run(cpu, i, kCodeBase + 4 * kFirst);
        };
        const CpuOptions options{.backend = backend, .code_cache_ops = 1};
        Cpu probe(memory, nullptr, options);
        fill(probe, kFirst);
        const auto capacity = static_cast<std::uint32_t>(probe.Stats().traces);
        Check(probe.Stats().flushes == 1 && probe.Stats().indirect_misses == 2, name + " jump cache is used");
        bool flushed = false;
        for (std::uint32_t count = capacity - 4; count < capacity; ++count) {
            Cpu cpu(memory, nullptr, options);
            fill(cpu, count);
            const bool full = cpu.Stats().flushes == 0;
            bool ok = run(cpu, 0, 0x2000000) == StopReason::FetchFault;
            for (const std::uint32_t target : {kSecond, kFirst}) {
                ok = ok && run(cpu, 0, kCodeBase + 4 * target) == StopReason::SupervisorCall &&
                     cpu.State().regs[1] == (target == kFirst ? 42 : 43);
            }
            flushed = flushed || (full && cpu.Stats().flushes == 1);
            Check(ok, name + " stale jump cache after fault, " + std::to_string(count) + " traces");
        }
        Check(flushed, name + " stale jump cache: no flush between filling and checking");
    }
    {  // arena flush while running: many traces in a minimal cache
        AddressSpace memory;
        constexpr std::uint32_t kFunctions = 4096;
        Pages code(kFunctions * 8 + 0x1000);
        Check(memory.Map(GuestAddress{kCodeBase}, code.data, code.size, Permission::Read | Permission::Execute),
              "map arena code");
        std::vector<std::uint32_t> words;
        // loop: add r2, r3, r1, lsl #3 ; blx r2 ; add r1, r1, #1 ; cmp r1, r4 ; blt loop ; svc
        for (const std::uint32_t word :
             {0xE0832181U, 0xE12FFF32U, 0xE2811001U, 0xE1510004U, 0xBAFFFFFAU, 0xEF000000U}) {
            words.push_back(word);
        }
        words.resize(1024, 0xEF000000);
        for (std::uint32_t i = 0; i < kFunctions; ++i) {
            words.push_back(0xE2800001);  // add r0, r0, #1
            words.push_back(0xE12FFF1E);  // bx lr
        }
        std::memcpy(code.data, words.data(), words.size() * 4);
        Cpu cpu(memory, nullptr, {.backend = backend, .code_cache_ops = 1});
        cpu.State().regs[3] = kCodeBase + 0x1000;
        cpu.State().regs[4] = kFunctions;
        cpu.State().regs[15] = kCodeBase;
        const RunResult result = cpu.Run(10'000'000);
        Check(result.reason == StopReason::SupervisorCall && cpu.State().regs[0] == kFunctions &&
                  result.executed == kFunctions * 7 + 1,
              name + " arena flush");
        Check(backend == Backend::Reference || cpu.Stats().flushes > 0, name + " arena flush count");
    }
}

}  // namespace

int main(int argc, char** argv) {
    FamilyTest();
    ContractTests(Backend::Reference);
    for (const Backend backend : kKernels) {
        if (IsBackendAvailable(backend)) ContractTests(backend);
    }
    const std::uint64_t programs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 3000;
    DifferentialTest(programs, false);
    DifferentialTest(programs, true);
    Report(failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
