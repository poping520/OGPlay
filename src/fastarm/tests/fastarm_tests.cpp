#include "fastarm/cpu.h"
#include "../page_buffer.h"
#include "kernels.h"
#include "neon.h"
#include "random_neon.h"
#include "random_program.h"
#include "translator.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <thread>

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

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
    Pages(PageArena& arena, std::uint32_t address, std::size_t bytes)
        : data(arena.Allocate(GuestAddress{address}, bytes)), size(bytes) {}

    std::uint8_t* data;
    std::size_t size;
};

struct Machine {
    explicit Machine(Backend backend, Host* host = nullptr, std::uint32_t code_cache_ops = 1U << 20)
        : cpu(memory, host, {.backend = backend, .code_cache_ops = code_cache_ops, .profile_interval = 20}) {
        memory.SetDirectBase(arena.Base());
        Check(memory.Map(GuestAddress{kCodeBase}, code.data, code.size,
                         Permission::Read | Permission::Write | Permission::Execute),
              "map code");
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
        std::memset(code.data + units.size() * sizeof(Unit), 0, code.size - units.size() * sizeof(Unit));
        cpu.InvalidateCode(GuestAddress{kCodeBase}, code.size);
    }

    void Load(std::initializer_list<std::uint32_t> words) { Load(std::vector<std::uint32_t>(words)); }

    void LoadThumb(std::initializer_list<std::uint16_t> halves) {
        Load(std::vector<std::uint16_t>(halves));
        cpu.State().regs[15] = kCodeBase;
        cpu.State().cpsr = 0x30;
    }

    // Changes one unit of code and reports exactly that.
    template <typename Unit>
    void Patch(std::uint32_t offset, Unit unit) {
        std::memcpy(code.data + offset, &unit, sizeof(unit));
        cpu.InvalidateCode(GuestAddress{kCodeBase + offset}, sizeof(unit));
    }

    PageArena arena;
    AddressSpace memory;
    Pages code{arena, kCodeBase, kCodeSize};
    Pages low{arena, kDataBase, kDataSize / 2};
    Pages high{arena, kDataBase + kDataSize / 2, kDataSize / 2};
    Cpu cpu;
};

bool SameResult(const RunResult& a, const RunResult& b) {
    return a.reason == b.reason && a.executed == b.executed &&
           (a.reason != StopReason::MemoryFault ||
            (a.fault_address == b.fault_address && a.fault_access == b.fault_access)) &&
           a.svc_immediate == b.svc_immediate;
}

void SetState(Cpu& cpu, const test::Program& program) {
    cpu.State().regs = program.registers;
    cpu.State().cpsr = program.cpsr;
    cpu.Vfp().regs = program.vfp;
    cpu.Vfp().fpscr = program.fpscr;
}

bool SameState(Cpu& a, Cpu& b) {
    return a.State().regs == b.State().regs && a.State().cpsr == b.State().cpsr && a.Vfp().regs == b.Vfp().regs &&
           a.Vfp().fpscr == b.Vfp().fpscr;
}

const char* ProgramName(bool thumb, bool vfp) {
    return thumb ? (vfp ? "thumb vfp" : "thumb") : (vfp ? "a32 vfp" : "a32");
}

// Every kernel must match the reference interpreter in registers, flags, memory, stop and retired count,
// including when the budget splits the program at arbitrary points.
void DifferentialTest(std::uint64_t programs, bool thumb, bool vfp) {
    Machine reference(Backend::Reference);
    std::uint64_t executed = 0;
    std::uint64_t faults = 0;
    std::uint64_t promotions = 0;
    for (const Backend backend : kKernels) {
        if (!IsBackendAvailable(backend)) continue;
        Machine kernel(backend);
        for (std::uint64_t seed = 1; seed <= programs && failures < 5; ++seed) {
            const test::Program program = test::MakeProgram(seed, thumb, vfp);
            test::Random random(seed + 77);
            for (Machine* machine : {&reference, &kernel}) {
                machine->Load(program.code);
                for (std::size_t i = 0; i < machine->low.size; ++i) {
                    machine->low.data[i] = static_cast<std::uint8_t>(i * 7 + seed);
                    machine->high.data[i] = static_cast<std::uint8_t>(i * 13 + seed);
                }
                SetState(machine->cpu, program);
            }
            for (int round = 0; round < 40; ++round) {
                const std::uint64_t budget = random.Below(4) == 0 ? 1 + random.Below(200) : 100000;
                const RunResult expected = reference.cpu.Run(budget);
                const RunResult actual = kernel.cpu.Run(budget);
                executed += actual.executed;
                const CpuState& a = reference.cpu.State();
                const CpuState& b = kernel.cpu.State();
                const bool same = SameResult(expected, actual) && SameState(reference.cpu, kernel.cpu) &&
                                  std::memcmp(reference.low.data, kernel.low.data, kernel.low.size) == 0 &&
                                  std::memcmp(reference.high.data, kernel.high.data, kernel.high.size) == 0;

                if (!same) {
                    Check(false, std::string(BackendName(backend)) + " " + ProgramName(thumb, vfp) + " seed " +
                                     std::to_string(seed) + " executed " + std::to_string(expected.executed) + "/" +
                                     std::to_string(actual.executed) + " reason " +
                                     std::to_string(static_cast<int>(expected.reason)) + "/" +
                                     std::to_string(static_cast<int>(actual.reason)) + " cpsr " + Hex(a.cpsr) + "/" +
                                     Hex(b.cpsr) + " fpscr " + Hex(reference.cpu.Vfp().fpscr) + "/" +
                                     Hex(kernel.cpu.Vfp().fpscr));
                    for (unsigned i = 0; i < 64; ++i) {
                        const std::uint32_t x = reference.cpu.Vfp().regs[i];
                        const std::uint32_t y = kernel.cpu.Vfp().regs[i];
                        if (x != y) Report("  s" + std::to_string(i) + " " + Hex(x) + " / " + Hex(y));
                    }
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
    Report(std::string("differential ") + ProgramName(thumb, vfp) + ": " + std::to_string(executed) +
           " instructions, " + std::to_string(faults) + " faults, " + std::to_string(promotions) + " promotions");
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
    for (std::size_t id = 0; id < static_cast<std::size_t>(OpId::CALL); ++id) {
        const std::uint32_t size = fastarm_arm64_families[id][1];
        Check(size != 0 && size % (16U << (4 * kOpArity[id])) == 0, "handler family " + std::to_string(id));
    }
#endif
}

void ReturnMetadataTest() {
#if FASTARM_HAS_ARM64_KERNEL
    Machine machine(Backend::Arm64Threaded);
    std::vector<std::uint32_t> words(kMaxTraceInstructions);
    for (unsigned i = 0; i < words.size(); ++i)
        words[i] = 0xE2800001U + i;  // add r0, r0, #i+1
    words[0] = 0xF57FF04F;           // DSB
    words[1] = 0xF57FF05F;           // DMB ends the first call
    words[2] = 0xF57FF04F;           // DSB starts a call spanning the rest of the trace
    words.back() = 0xF2020D44;       // vadd.f32 q0, q1, q2
    machine.Load(words);

    CpuStats stats{};
    Translator translator(machine.memory, Arm64Kernel(), 4096, stats);
    std::uint32_t entry;
    bool flushed;
    Check(translator.FindOrTranslate(kCodeBase, entry, flushed), "translate full compact trace");
    unsigned returns = 0;
    for (unsigned i = 1; i <= stats.translated_ops; ++i) {
        if (translator.Ops()[i] != Arm64Kernel().encode({OpId::RETURN})) continue;
        const unsigned last = returns++ == 0 ? 0 : kMaxTraceInstructions - 1;
        const auto& info = translator.Info(i);
        Check(info.ordinal == last && info.pc == kCodeBase + 4 * last && info.insn == words[last] && info.last,
              "RETURN metadata belongs to the last instruction of the call");
    }
    Check(returns == 2, "interior and trace-final RETURN");
#endif
}

// Looks at the floating-point state from inside of a trace, and serves a device page with it.
class VfpHost : public Host {
public:
    SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t immediate) override {
        if (immediate == 0) return SupervisorAction::Stop;
        Look();
        cpu->Vfp().regs[0] = std::bit_cast<std::uint32_t>(5.0F);
        cpu->Vfp().fpscr = 0x60C00000;  // round towards zero, Z and C, no exceptions
        return SupervisorAction::Continue;
    }

    bool ReadMemory(GuestAddress address, std::uint32_t, std::uint32_t& value) override {
        Look();
        value = std::bit_cast<std::uint32_t>(3.0F) + (Value(address) & 4);
        return (Value(address) >> 12) == 0x40000;
    }

    bool WriteMemory(GuestAddress address, std::uint32_t, std::uint32_t value) override {
        Look();
        written = value;
        return (Value(address) >> 12) == 0x40000;
    }

    void Look() {
        fpscr = cpu->Vfp().fpscr;
        rounding = std::fegetround();
        volatile float zero = 0.0F;
        host = 1.0F / zero;  // leaves a flag that is not the guest's
    }

    Cpu* cpu = nullptr;
    std::uint32_t fpscr = 0;
    std::uint32_t written = 0;
    int rounding = 0;
    volatile float host = 0;
};

void VfpContractTests(Backend backend) {
    const std::string name = std::string(BackendName(backend)) + " vfp ";
    constexpr std::uint32_t kInexact = 1U << 4;
    const auto bits = [](float value) { return std::bit_cast<std::uint32_t>(value); };
    VfpHost host;
    Machine machine(backend, &host);
    host.cpu = &machine.cpu;
    auto& vfp = machine.cpu.Vfp();
    const auto run = [&](std::initializer_list<std::uint32_t> words) {
        machine.Load(words);
        machine.cpu.State().regs[15] = kCodeBase;
        return machine.cpu.Run(1000);
    };
    std::fesetround(FE_UPWARD);
    std::feclearexcept(FE_ALL_EXCEPT);
    {  // a hook in the middle sees complete state, changes it, and runs in the environment of the embedder
        vfp = {};
        vfp.regs[0] = bits(1.0F);
        vfp.regs[1] = bits(3.0F);
        const RunResult result = run({
            0xEE801A20,  // vdiv s2, s0, s1
            0xEEB40A60,  // vcmp s0, s1
            0xEF000001,  // svc #1
            0xEE802A20,  // vdiv s4, s0, s1
            0xEEF1FA10,  // vmrs APSR_nzcv, fpscr
            0xEF000000,
        });
        Check(result.reason == StopReason::SupervisorCall && result.executed == 6, name + "stop");
        Check(host.fpscr == (0x80000000 | kInexact) && host.rounding == FE_UPWARD, name + "state in a hook");
        Check(vfp.regs[2] == 0x3EAAAAAB && vfp.regs[4] == 0x3FD55555, name + "rounding modes");
        Check(vfp.fpscr == (0x60C00000 | kInexact) && machine.cpu.State().cpsr >> 28 == 6, name + "flags after a hook");
        Check(std::fegetround() == FE_UPWARD, name + "host rounding mode");
    }
    {  // The normalized product has bit 127 set. Shifting it right past the high limb must zero-fill.
        vfp = {};
        vfp.regs[7] = 8;
        vfp.regs[9] = 0x3A000000;                           // 2^-11
        const auto result = run({0xEE231AA4, 0xEF000000});  // vmul.f32 s2, s7, s9; svc #0
        Check(result.executed == 2 && vfp.regs[2] == 0 && vfp.fpscr == (8 | kInexact), name + "tiny product");
    }
    {  // The product rounds to the smallest normal. The final sum is far from the boundary.
        vfp = {};
        vfp.regs[0] = bits(1.0F);
        vfp.regs[2] = 0x00800001;
        vfp.regs[4] = 0x3F7FFFFE;
        const auto result = run({0xEE010A02, 0xEF000000});  // vmla.f32 s0, s2, s4
        Check(result.executed == 2 && vfp.regs[0] == bits(1.0F) && vfp.fpscr == (8 | kInexact),
              name + "tininess before rounding the intermediate product");
    }
    for (const auto nan : {0x7FC01234U, 0x7F801234U}) {
        vfp = {};
        vfp.regs[0] = nan;
        const auto result = run({
            0xEEB50A40,  // vcmp s0, #0
            0xEEF13A10,  // vmrs r3, fpscr
            0xEEB40AC1,  // vcmpe s0, s2
            0xEF000000,
        });
        const bool signalling = (nan & 0x00400000) == 0;
        Check(result.executed == 4 && machine.cpu.State().regs[3] == (0x30000000U | signalling) &&
                  vfp.fpscr == 0x30000001,
              name + "unordered comparison exceptions");
    }
    {  // VMRS observes active exceptions. VMSR replaces them and changes the rounding for the next division.
        vfp = {};
        vfp.regs[0] = bits(1.0F);
        vfp.regs[3] = bits(3.0F);
        auto& regs = machine.cpu.State().regs;
        regs[0] = 0x60C00001;
        const auto result = run({
            0xEE801A20,  // vdiv s2, s0, s1 (divide by zero)
            0xEEF13A10,  // vmrs r3, fpscr
            0xEEE10A10,  // vmsr fpscr, r0
            0xEE802A21,  // vdiv s4, s0, s3
            0xEEF14A10,  // vmrs r4, fpscr
            0xEF000000,
        });
        Check(result.executed == 6 && regs[3] == 2 && regs[4] == (regs[0] | kInexact) && vfp.regs[4] == 0x3EAAAAAA &&
                  vfp.fpscr == regs[4],
              name + "replace and accumulate FPSCR exceptions");
    }
    {  // values from and to a device, used by the instruction behind
        vfp = {};
        vfp.regs[8] = bits(1.0F);
        machine.cpu.State().regs[2] = 0x40000000;
        const RunResult result = run({
            0xED920A00,  // vldr s0, [r2]
            0xEE700A04,  // vadd s1, s0, s8
            0xEDC20A00,  // vstr s1, [r2]
            0xEE201AA0,  // vmul s2, s1, s1
            0xED923B00,  // vldr d3, [r2]
            0xEE334B03,  // vadd d4, d3, d3
            0xEF000000,
        });
        Check(result.reason == StopReason::SupervisorCall && result.executed == 7, name + "device stop");
        Check(vfp.regs[1] == bits(4.0F) && host.written == bits(4.0F) && vfp.regs[2] == bits(16.0F), name + "device");
        const double d3 = std::bit_cast<double>(std::uint64_t{bits(3.0F) + 4} << 32 | bits(3.0F));
        Check((std::uint64_t{vfp.regs[9]} << 32 | vfp.regs[8]) == std::bit_cast<std::uint64_t>(d3 * 2),
              name + "device d");
        Check(std::fegetround() == FE_UPWARD, name + "host rounding mode after a device access");
    }
    {  // the modes of the guest are back after hooks for memory and for a conditional SVC, those of the host for a Run
        vfp = {};
        vfp.fpscr = 0x00C00000;  // round towards zero
        vfp.regs[0] = bits(1.0F);
        vfp.regs[2] = bits(3.0F);
        machine.cpu.State().regs[2] = 0x40000000;
        const RunResult result = run({
            0xEE801A01,  // vdiv s2, s0, s2
            0xEDD21A00,  // vldr s3, [r2]
            0xEE802A21,  // vdiv s4, s0, s3
            0xE3520000,  // cmp r2, #0
            0x1F000001,  // svcne #1, which sets s0 to 5
            0xEE803A21,  // vdiv s6, s0, s3
            0xEF000000,
        });
        Check(result.executed == 7 && vfp.regs[2] == 0x3EAAAAAA && vfp.regs[4] == 0x3EAAAAAA &&
                  vfp.regs[6] == 0x3FD55555 && host.fpscr == (0x00C00000 | kInexact) && host.rounding == FE_UPWARD,
              name + "modes after hooks");
        std::feclearexcept(FE_ALL_EXCEPT);
        machine.Load({0xE2800001, 0xEF000000});  // add r0, r0, #1
        machine.cpu.State().regs[15] = kCodeBase;
        Check(machine.cpu.Run(1000).executed == 2 && vfp.fpscr == (0x60C00000 | kInexact) &&
                  !std::fetestexcept(FE_ALL_EXCEPT) && std::fegetround() == FE_UPWARD,
              name + "integer code afterwards");
    }
    {  // a doubleword across host pages that are apart, and one that ends at a page without a mapping
        vfp = {};
        vfp.regs[20] = bits(-1.0F);
        vfp.regs[0] = 0x11111111;
        vfp.regs[1] = 0x22222222;
        machine.cpu.State().regs[2] = kDataBase + kDataSize / 2 - 4;
        machine.cpu.State().regs[3] = kDataBase + kDataSize - 4;
        const RunResult result = run({
            0xEEF1AACA,  // vsqrt s21, s20
            0xED820B00,  // vstr d0, [r2]
            0xED921B00,  // vldr d1, [r2]
            0xEEB02B41,  // vmov d2, d1
            0xED831B00,  // vstr d1, [r3]
        });
        Check(vfp.regs[2] == 0x11111111 && vfp.regs[5] == 0x22222222, name + "doubleword across pages");
        Check(result.reason == StopReason::MemoryFault && result.executed == 4 &&
                  Value(result.fault_address) == kDataBase + kDataSize && machine.high.data[machine.high.size - 4] == 0,
              name + "doubleword fault");
    }
    Check((vfp.fpscr & 1) != 0 && !std::fetestexcept(FE_INVALID), name + "exceptions of the guest alone");
    std::fesetround(FE_TONEAREST);
}

// Neighbours of valid VFP instructions must be refused without any effect. The oracle looks at far more of them.
void VfpEncodingTests(Backend backend) {
    Machine machine(backend);
    constexpr std::uint32_t kMove = 0xEEB01A40;  // vmov s2, s0
    for (const bool thumb : {false, true}) {
        const auto check = [&](std::uint32_t word, bool valid, bool it) {
            std::vector<std::uint32_t> words{kMove, word, thumb ? 0xDF00DF00 : 0xEF000000};
            if (thumb) {
                for (std::uint32_t i = 0; i < 2; ++i)
                    words[i] = words[i] << 16 | words[i] >> 16;
                if (it) words[0] = 0xBF00 | 0xBF080000;  // nop; it eq
            }
            machine.Load(words);
            CpuState before;
            for (std::uint32_t i = 0; i < 15; ++i)
                before.regs[i] = kDataBase + 64 * i;
            before.regs[15] = kCodeBase;
            before.cpsr = thumb ? 0x40000030 : 0x40000010;
            VfpState vfp{};
            for (std::uint32_t i = 0; i < 64; ++i)
                vfp.regs[i] = 0x40000000 + i;
            vfp.fpscr = 0x80C00010;
            machine.cpu.State() = before;
            machine.cpu.Vfp() = vfp;
            const RunResult result = machine.cpu.Run(1000);
            const std::string name = std::string(BackendName(backend)) + (thumb ? " thumb " : " a32 ") +
                                     std::to_string(word) + (it ? " in IT" : "");
            if (valid) {
                Check(result.reason == StopReason::SupervisorCall, name + " is valid");
                return;
            }
            before.regs[15] += 4;
            if (it) {
                before.cpsr |= 0x800;
            } else {
                vfp.regs[2] = vfp.regs[0];
            }
            const CpuState& state = machine.cpu.State();
            Check(result.reason == StopReason::UnsupportedInstruction && result.executed == (it ? 2 : 1) &&
                      state.regs == before.regs && state.cpsr == before.cpsr && machine.cpu.Vfp().regs == vfp.regs &&
                      machine.cpu.Vfp().fpscr == vfp.fpscr,
                  name + " is refused");
        };
        for (const bool it : {false, true}) {
            if (it && !thumb) continue;
            for (const std::uint32_t word : {0xEEB70A00, 0xEEB70B00, 0xEEB50A40, 0xEEB50BC0})  // vmov, vcmp, vcmpe
                check(word, true, it);
            for (const std::uint32_t word : {0xEEB70A20, 0xEEB70A80, 0xEEB70BA0, 0xEEB50A41, 0xEEB50A60, 0xEEB50BC8,
                                             0xEEA00A00, 0xEEB60A40, 0xEEE00A10, 0xEE000A30, 0xEE00FA10, 0xECF20B42}) {
                check(word, false, it);
            }
            check(0xEC9F2B02, !thumb, it);            // vldm pc, {d2}
            if (thumb) check(0xED8F2A00, false, it);  // vstr s4, [pc]
        }
    }
}

// These forms include legal operations that the pinned Dynarmic cannot serve as an oracle for.
void NeonTests(Backend backend) {
    const std::string name = std::string(BackendName(backend)) + " NEON ";
    Machine m(backend);
    auto& r = m.cpu.State().regs;
    auto& fp = m.cpu.Vfp();
    const auto run = [&](std::initializer_list<std::uint32_t> code) {
        m.Load(code);
        r[15] = kCodeBase;
        m.cpu.State().cpsr = 0xA0000010;
        return m.cpu.Run(1000);
    };
    fp.regs[2] = 0x80017F03;
    fp.regs[4] = 0x010101FF;
    auto result = run({0xF2020511, 0xEEF13A10, 0xEF000000});  // vqrshl.s8; vmrs
    Check(result.executed == 3 && fp.regs[0] == 0x80027F02 && r[3] == 0x08000000 && fp.fpscr == r[3],
          name + "round and saturate");
    fp.regs[2] = ~0U;
    fp.regs[3] = 0x7FFFFFFF;
    fp.regs[4] = 1;
    fp.fpscr = 0;
    result = run({0xF2310012, 0xEEF13A10, 0xEEE14A10, 0xEF000000});  // vqadd.s64; vmrs; vmsr
    Check(result.executed == 4 && fp.regs[0] == ~0U && fp.regs[1] == 0x7FFFFFFF && r[3] == 0x08000000 && !fp.fpscr,
          name + "QC clear");
    fp = {};
    fp.regs[2] = fp.regs[3] = fp.regs[4] = fp.regs[5] = 0x3F800001;
    run({0xF2010F12, 0xEF000000});  // vrecps, the multiply rounds before subtraction
    Check(fp.regs[0] == 0x3F7FFFFC && fp.fpscr == 16, name + "reciprocal step");
    run({0xF2210F12, 0xEF000000});
    Check(fp.regs[0] == 0x3F7FFFFE && fp.fpscr == 16, name + "reciprocal square root step");
    fp.fpscr = 0;
    run({0xF3BB0501, 0xEF000000});
    Check(fp.regs[0] == 0x3F7F8000 && !fp.fpscr, name + "estimate uses only D lanes");
    r[0] = 0x92;
    run({0xEEE00B10, 0xEE711B70, 0xEF000000});
    Check(r[1] == 0xFFFFFF92 && fp.regs[3] == 0x92929292, name + "core duplication and signed extraction");

    fp = {};
    fp.regs[4] = 0x3F800000;
    fp.regs[8] = 0x33800000;  // 1 + half an ulp
    fp.regs[5] = 1;
    fp.regs[6] = 0x7F800001;
    fp.fpscr = 0x00400000;  // VFP rounds up
#if FASTARM_HAS_ARM64_KERNEL
    std::uint64_t host_before, host_after;
    asm volatile("mrs %0, fpsr" : "=r"(host_before));
    asm volatile("msr fpsr, %0" ::"r"(std::uint64_t{0x08000000}));
#endif
    std::fenv_t saved;
    std::fegetenv(&saved);
    std::fesetround(FE_DOWNWARD);
    std::feclearexcept(FE_ALL_EXCEPT);
    result = run({0xEE320A04, 0xF2020D44, 0xEEF13A10, 0xEE321A04, 0xEF000000});
    const bool restored = std::fegetround() == FE_DOWNWARD && !std::fetestexcept(FE_ALL_EXCEPT);
#if FASTARM_HAS_ARM64_KERNEL
    asm volatile("mrs %0, fpsr" : "=r"(host_after));
#endif
    std::fesetenv(&saved);
#if FASTARM_HAS_ARM64_KERNEL
    asm volatile("msr fpsr, %0" ::"r"(host_before));
    Check(host_after == 0x08000000, name + "restore host QC");
#endif
    Check(result.executed == 5 && restored && fp.regs[0] == 0x3F800000 && fp.regs[1] == 0 && fp.regs[2] == 0x3F800001 &&
              r[3] == 0x00400091 && fp.fpscr == r[3],
          name + "standard mode and host restoration");

#if defined(_M_X64) || defined(__x86_64__)
    for (const unsigned mode : {0x00400000U, 0x01400000U}) {
        fp = {};
        fp.fpscr = mode;  // round up, with and without FZ
        fp.regs[0] = fp.regs[4] = 0x3F800000;
        fp.regs[8] = 0x33800000;
        fp.regs[6] = 0x7F800001;  // outside D2
        const auto before = m.cpu.Stats().slow_executions;
        const auto host = _mm_getcsr();
        _mm_setcsr(0xBF81);  // round down, FTZ, invalid flag
        // Scalar divide by zero, NEON add at half an ulp, VMRS, scalar add at half an ulp.
        result = run({0xEE801A20, 0xF2020D04, 0xEEF13A10, 0xEE321A04, 0xEF000000});
        const auto after = _mm_getcsr();
        _mm_setcsr(host);
        Check(result.executed == 5 && after == 0xBF81 && fp.regs[0] == 0x3F800000 && fp.regs[2] == 0x3F800001 &&
                  r[3] == (mode | 0x12) && fp.fpscr == r[3],
              name + "scalar and D rounding, cumulative flags and host MXCSR");
        if (backend != Backend::Reference)
            Check(m.cpu.Stats().slow_executions == before + 1 + (mode >> 24 ? 2 : 0),
                  name + "only SVC and FZ scalars replay");
    }
    fp = {};
    fp.regs[0] = 0x3F800000;
    fp.regs[4] = fp.regs[8] = 0x00800000;
    // VDIV sets DZC. VMLA flushes FLT_MIN squared to zero with UFC, without the trial multiply's IXC.
    result = run({0xEE801A20, 0xF2020D54, 0xEEF13A10, 0xEF000000});
    Check(result.executed == 4 && fp.regs[0] == 0x3F800000 && r[3] == 0xA && fp.fpscr == r[3],
          name + "rollback of flushed intermediate product");
#endif

    for (unsigned i = 0; i < 24; i++)
        m.low.data[i] = static_cast<std::uint8_t>(i + 1);
#if defined(_M_X64) || defined(__x86_64__)
    // VLD1 with a register increment and no alignment qualifier, VST1 with 64-bit alignment and post-increment.
    r[0] = kDataBase + 1;
    r[1] = kDataBase + 96;
    r[2] = 12;
    const auto slow = m.cpu.Stats().slow_executions;
    result = run({0xF4200A82, 0xF4010A5D, 0xEF000000});
    Check(result.executed == 3 && r[0] == kDataBase + 13 && r[1] == kDataBase + 112 &&
              !std::memcmp(m.low.data + 1, m.low.data + 96, 16) &&
              (backend == Backend::Reference || m.cpu.Stats().slow_executions == slow + 1),
          name + "direct unaligned VLD1 and aligned VST1");
#endif
    r[0] = kDataBase;
    r[1] = kDataBase + 64;
    result = run({0xF420044D, 0xF401044D, 0xEF000000});
    Check(result.executed == 3 && r[0] == kDataBase + 24 && r[1] == kDataBase + 88 && fp.regs[0] == 0x08070201 &&
              !std::memcmp(m.low.data, m.low.data + 64, 24),
          name + "interleaved writeback");
    r[2] = kDataBase + kDataSize / 2 - 7;
    result = run({0xF4020A8D, 0xEF000000});
    Check(result.executed == 2 && r[2] == kDataBase + kDataSize / 2 + 9 && m.high.data[0] == 20,
          name + "cross-page store");
    for (unsigned w : {0xF4220A8DU, 0xF4020A8DU, 0xF42208ADU}) {
        const auto before = fp;
        const auto addr = kDataBase + kDataSize - 8;
        r[2] = addr;
        result = run({w, 0xE3A02000, 0xEF000000});
        Check(result.reason == StopReason::MemoryFault && result.executed == 0 && r[15] == kCodeBase &&
                  Value(result.fault_address) == (w == 0xF42208AD ? addr : addr + 8) && r[2] == addr &&
                  fp.regs == before.regs && m.high.data[m.high.size - 8] == 0,
              name + "precise transfer " + Hex(w));
    }
    for (unsigned w : {0xF2021D44U, 0xF2020C54U, 0xF3BA040AU, 0xF4200B8FU, 0xF4A00CCFU, 0xF46FFA8FU, 0xF3B20342U}) {
        const auto before = fp;
        result = run({w, 0xEF000000});
        Check(result.reason == StopReason::UnsupportedInstruction && !result.executed && r[15] == kCodeBase &&
                  fp.regs == before.regs && fp.fpscr == before.fpscr,
              name + "illegal " + Hex(w));
    }
    m.LoadThumb({0xBF08, 0xEF02, 0x0D44, 0xDF00});
    fp.regs[0] = 9;
    Check(m.cpu.Run(1000).executed == 3 && fp.regs[0] == 9, name + "failed IT condition");
}

// Compare a full threaded trace with the portable lane semantics, including aliases and
// all register widths. Invalid encodings have their own negative tests above.
void NeonDifferential(std::uint64_t programs) {
    Machine ref(Backend::Reference), fast(DefaultBackend());
    test::Random random(99);
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; i < programs; i++) {
        const bool thumb = i & 1;
        std::vector<std::uint32_t> code;
        while (code.size() < 48)
            code.push_back(test::EncodeNeon(test::RandomNeon(random), thumb));
        code.push_back(thumb ? 0xDF00 : 0xEF000000);
        for (auto& v : ref.cpu.Vfp().regs)
            v = random.Below(2) ? test::InterestingValue(random) : random.Next();
        ref.cpu.Vfp().fpscr = random.Next() & 0xF7C00000;
        fast.cpu.Vfp() = ref.cpu.Vfp();
        for (Machine* m : {&ref, &fast}) {
            m->Load(code);
            m->cpu.State().regs[15] = kCodeBase;
            m->cpu.State().cpsr = thumb ? 0x30 : 0x10;
        }
        const auto a = ref.cpu.Run(1000), b = fast.cpu.Run(1000);
        total += a.executed;
        if (!SameResult(a, b) || a.executed != 49 || ref.cpu.Vfp().regs != fast.cpu.Vfp().regs ||
            ref.cpu.Vfp().fpscr != fast.cpu.Vfp().fpscr || ref.cpu.State().cpsr != fast.cpu.State().cpsr) {
            Check(false, "NEON differential " + std::to_string(i) + " FPSCR " + Hex(ref.cpu.Vfp().fpscr) + "/" +
                             Hex(fast.cpu.Vfp().fpscr));
            return;
        }
    }
    Report("NEON differential: " + std::to_string(total) + " instructions");
}

// VDUP from a core register, transfers of one 32-bit lane and Thumb's STRD of one register twice.
void DuplicateAndLaneDifferential() {
    Machine ref(Backend::Reference), fast(DefaultBackend());
    test::Random random(11);
    const auto run = [&](std::uint32_t word, bool thumb, std::uint32_t address) {
        for (auto& v : ref.cpu.Vfp().regs)
            v = random.Next();
        fast.cpu.Vfp() = ref.cpu.Vfp();
        std::array<std::uint32_t, 15> registers{};
        for (auto& v : registers)
            v = random.Next();
        registers[2] = address;
        registers[3] = 12;
        StopReason reasons[2]{};
        for (Machine* m : {&ref, &fast}) {
            for (unsigned i = 0; i < 64; ++i)
                m->low.data[i] = static_cast<std::uint8_t>(i * 7 + 1);
            if (thumb)
                m->LoadThumb({std::uint16_t(word >> 16), std::uint16_t(word), 0xDF00});
            else
                m->Load({word, 0xEF000000});
            std::copy(registers.begin(), registers.end(), m->cpu.State().regs.begin());
            m->cpu.State().regs[15] = kCodeBase;
            m->cpu.State().cpsr = thumb ? 0x30 : 0x10;
            reasons[m == &fast] = m->cpu.Run(1000).reason;
        }
        Check(reasons[0] == reasons[1] && ref.cpu.State().regs == fast.cpu.State().regs &&
                  ref.cpu.Vfp().regs == fast.cpu.Vfp().regs && std::memcmp(ref.low.data, fast.low.data, 64) == 0,
              "duplicate or lane " + Hex(word) + " at " + Hex(address));
    };
    for (std::uint32_t size : {0x00400000U, 0x00000020U, 0U}) {
        for (std::uint32_t q : {0U, 0x00200000U}) {
            for (std::uint32_t rt = 0; rt < 15; ++rt)
                run(0xEE800B10 | size | q | random.Below(8) << 17 | random.Below(2) << 7 | rt << 12, false, kDataBase);
        }
    }
    for (std::uint32_t address : {kDataBase + 16, kDataBase + 18, 0xFFFF0000U}) {
        for (std::uint32_t lane : {0U, 1U}) {
            for (std::uint32_t load : {0U, 1U}) {
                for (std::uint32_t rm : {15U, 13U, 3U}) {
                    run(0xF4820800 | load << 21 | random.Below(2) << 22 | random.Below(16) << 12 | lane << 7 | rm,
                        false, address);
                }
            }
        }
        for (std::uint32_t rt : {0U, 1U, 7U, 14U}) {
            run(0xE9C20001 | rt << 12 | rt << 8, true, address);  // offset
            run(0xE9620001 | rt << 12 | rt << 8, true, address);  // decrement before
            run(0xE8E20001 | rt << 12 | rt << 8, true, address);  // increment after
        }
    }
}

// Advanced SIMD between scalar VFP, where the kernel only switches the modes of the host if the operands call for it. The
// elements are close to the limits of that decision.
void NeonInScalarModes(std::uint64_t programs) {
    constexpr std::uint32_t kExponents[] = {0,   1,   24,  51,  75,  76,  77,  101, 102,
                                            126, 127, 128, 178, 251, 252, 253, 254, 255};
    constexpr std::uint32_t kFractions[] = {0, 1, 0x3FFFFF, 0x400000, 0x7FFFFF};
    Machine ref(Backend::Reference), fast(DefaultBackend());
    test::Random random(7);
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; i < programs; i++) {
        const std::uint32_t narrow = random.Below(12);  // most programs stay clear of NaN and denormal numbers
        std::vector<std::uint32_t> code;
        while (code.size() < 12) {
            code.push_back(0xEE300A20U | random.Below(8) << 12 | random.Below(8) << 16 | random.Below(8));  // VADD.F32
            auto w = 0xF2000000U | (random.Next() & 0x1FFFFFF);
            while (DecodeNeon(w).op < NeonOp::Recpe)
                w = 0xF2000000U | (random.Next() & 0x1FFFFFF);
            code.push_back(w);
        }
        code.push_back(0xEF000000);
        for (auto& v : ref.cpu.Vfp().regs) {
            const std::uint32_t exponent =
                narrow != 0 ? 76 + random.Below(177) : kExponents[random.Below(std::size(kExponents))];
            const std::uint32_t fraction =
                random.Below(2) != 0 ? random.Next() & 0x7FFFFF : kFractions[random.Below(std::size(kFractions))];
            v = random.Below(8) == 0 ? 0 : exponent << 23 | fraction;
            v |= random.Next() & 0x80000000;
        }
        if (narrow == 1) ref.cpu.Vfp().regs[random.Below(64)] = random.Next();
        ref.cpu.Vfp().fpscr = random.Next() & (random.Below(4) != 0 ? 0x03000000 : 0x07C00000);
        fast.cpu.Vfp() = ref.cpu.Vfp();
        for (Machine* m : {&ref, &fast}) {
            m->Load(code);
            m->cpu.State().regs[15] = kCodeBase;
            m->cpu.State().cpsr = 0x10;
        }
        const auto a = ref.cpu.Run(1000), b = fast.cpu.Run(1000);
        total += a.executed;
        if (!SameResult(a, b) || a.executed != code.size() || ref.cpu.Vfp().regs != fast.cpu.Vfp().regs ||
            ref.cpu.Vfp().fpscr != fast.cpu.Vfp().fpscr) {
            Check(false, "NEON in scalar modes " + std::to_string(i) + " FPSCR " + Hex(ref.cpu.Vfp().fpscr) + "/" +
                             Hex(fast.cpu.Vfp().fpscr));
            return;
        }
    }
    Report("NEON in scalar modes: " + std::to_string(total) + " instructions");
}

void ExclusiveTests(Backend backend) {
    const std::string name = std::string(BackendName(backend)) + " exclusive ";
    Machine m(backend);
    auto& s = m.cpu.State();
    s.thread_pointer = 0x12345678;
    for (bool thumb : {false, true}) {
        for (unsigned i = 0; i < 4; i++) {
            const unsigned bytes = 1U << i;
            constexpr unsigned a32[] = {0xE1C01F92, 0xE1E01F92, 0xE1801F92, 0xE1A01F92};
            constexpr unsigned loads[] = {0xE8D02F4F, 0xE8D02F5F, 0xE8502F02, 0xE8D0247F};
            constexpr unsigned stores[] = {0xE8C02F41, 0xE8C02F51, 0xE8402102, 0xE8C02471};
            if (thumb)
                m.LoadThumb({std::uint16_t(loads[i] >> 16), std::uint16_t(loads[i]), 0x3201,
                             std::uint16_t(stores[i] >> 16), std::uint16_t(stores[i]), 0xEE1D, 0x3F70, 0xDF00});
            else
                m.Load({(a32[i] & 0xFFFF0FF0) | 0x0010200F, 0xE2822001, a32[i], 0xEE1D3F70, 0xEF000000});
            std::memset(m.low.data, 0x11, 16);
            s.regs[15] = kCodeBase;
            s.regs[0] = kDataBase;
            const auto result = m.cpu.Run(1000);
            const auto at = thumb && bytes == 4 ? 8 : 0;
            Check(result.executed == 5 && s.regs[1] == 0 && s.regs[3] == s.thread_pointer && m.low.data[at] == 0x12 &&
                      s.regs[2] == (bytes == 1   ? 0x12U
                                    : bytes == 2 ? 0x1112U
                                                 : 0x11111112U) &&
                      m.low.data[at + bytes] == 0x11 && (bytes != 8 || m.low.data[7] == 0x11),
                  name + "width " + std::to_string(bytes));
        }
    }
    m.Load({0xE1902F9F, 0xE1801F92, 0xEF000000, 0xF57FF01F, 0xE1801F92, 0xEF000000});
    Cpu other(m.memory, nullptr, {.backend = backend});
    auto reset = [&](Cpu& c) {
        c.State() = {};
        c.State().regs[0] = kDataBase;
        c.State().regs[15] = kCodeBase;
    };
    for (int mode = 0; mode < 5; mode++) {
        reset(m.cpu);
        reset(other);
        m.cpu.Run(1);
        if (mode == 0) other.Run(1000);  // same-value peer STREX still invalidates
        if (mode == 1) ++m.low.data[0];  // ordinary write, checked by the real CAS
        if (mode == 2) s.regs[15] = kCodeBase + 12;
        if (mode == 3) m.cpu.ClearExclusive();
        const auto result = m.cpu.Run(1000);
        Check(result.reason == StopReason::SupervisorCall && s.regs[1] == unsigned(mode != 4),
              name + "reservation " + std::to_string(mode));
    }
    for (auto w : {0xE1901F9EU, 0xE1800F91U, 0xE1B01F9FU, 0xEE1D3F50U, 0xFE1D3F70U}) {
        m.Load({w, 0xEF000000});
        reset(m.cpu);
        Check(m.cpu.Run(1000).reason == StopReason::UnsupportedInstruction, name + "illegal " + Hex(w));
    }
    m.Load({0xE1902F9F, 0xEF000000});
    reset(m.cpu);
    s.regs[0]++;
    Check(m.cpu.Run(1000).reason == StopReason::MemoryFault && s.regs[15] == kCodeBase, name + "unaligned");

    // An exclusive access cannot use the ordinary split read/write hooks as a CAS.
    struct Device final : Host {
        std::atomic<std::uint32_t> value{8};
        bool deny = false;

        SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t) override { return SupervisorAction::Stop; }

        bool ReadExclusive(GuestAddress address, std::uint32_t size, std::uint64_t& out) override {
            out = value.load();
            return size == 4 && Value(address) == 0x40000000;
        }

        bool CompareExchange(GuestAddress address, std::uint32_t size, std::uint64_t before, std::uint64_t after,
                             bool& exchanged) override {
            if (deny || size != 4 || Value(address) != 0x40000000) return false;
            auto expected = static_cast<std::uint32_t>(before);
            exchanged = value.compare_exchange_strong(expected, static_cast<std::uint32_t>(after));
            return true;
        }
    } device;

    Machine hooked(backend, &device);
    hooked.Load({0xE1902F9F, 0xE2822001, 0xE1801F92, 0xEF000000});
    auto& regs = hooked.cpu.State().regs;
    regs[0] = 0x40000000;
    regs[1] = 42;
    device.deny = true;
    auto denied = hooked.cpu.Run(1000);
    Check(denied.reason == StopReason::MemoryFault && denied.fault_access == AccessType::Write &&
              Value(denied.fault_address) == regs[0] && regs[1] == 42 && regs[15] == kCodeBase + 8 && device.value == 8,
          name + "CAS fault");
    device.deny = false;
    regs[15] = kCodeBase;
    Check(hooked.cpu.Run(1000).executed == 4 && device.value == 9 && regs[1] == 0, name + "CAS hook");

    m.LoadThumb({0xE850, 0x2F00, 0xF3BF, 0x8F2F, 0xE840, 0x2100, 0xDF00});
    s.regs[0] = kDataBase;
    Check(m.cpu.Run(1000).executed == 4 && s.regs[1] == 1, name + "Thumb CLREX");
    // STREXD may copy the same input to both halves. LDREXD still needs distinct outputs.
    std::uint64_t pair = 0x1234567889ABCDEFULL;
    std::memcpy(m.low.data, &pair, sizeof(pair));
    m.LoadThumb({0xE8D0, 0x237F, 0xE8C0, 0x2271, 0xDF00});
    auto stored = m.cpu.Run(1000);
    std::memcpy(&pair, m.low.data, sizeof(pair));
    Check(stored.reason == StopReason::SupervisorCall && stored.executed == 3 && !s.regs[1] &&
              pair == 0x89ABCDEF89ABCDEFULL,
          name + "Thumb STREXD repeated source");
    m.LoadThumb({0xE8D0, 0x227F, 0xDF00});
    Check(m.cpu.Run(1000).reason == StopReason::UnsupportedInstruction && s.regs[15] == kCodeBase,
          name + "Thumb LDREXD repeated destination");
    m.LoadThumb({0xBF08, 0xEE1D, 0x3F70, 0xDF00});
    s.regs[3] = 9;
    Check(m.cpu.Run(1000).executed == 3 && s.regs[3] == 9, name + "conditional TLS");
    s.cpsr = 0x10;
    m.Load({0xEE070FBA, 0xEE070F9A, 0xEE070F95, 0xEF000000});
    reset(m.cpu);
    Check(m.cpu.Run(1000).executed == 4, name + "legacy CP15 barriers");
}

// Exercise both directions of the race. Force ordinary accesses through the reference
// interpreter, which also handles the last few instructions of a threaded Run.
void ConcurrentAlignedAccessTest(bool exclusive_writer) {
    Machine m(Backend::Reference);
    Cpu peer(m.memory);
    Cpu& writer = exclusive_writer ? peer : m.cpu;
    Cpu& reader = exclusive_writer ? m.cpu : peer;
    // Toggle a word between 0 and ~0. The reader traps if (value + 1) > 1.
    m.Load({0xE5801000, 0xE5802000, 0xEAFFFFFC,              // STR, STR, B
            0xE1903F9F, 0xE1E03003, 0xE1804F93, 0xEAFFFFFB,  // LDREX, MVN, STREX, B
            exclusive_writer ? 0xE5903000U : 0xE1903F9FU, 0xE2834001, 0xE3540001, 0x9AFFFFFB, 0xEF000000});
    writer.State().regs[0] = reader.State().regs[0] = kDataBase;
    writer.State().regs[2] = ~0U;
    writer.State().regs[15] = kCodeBase + (exclusive_writer ? 12 : 0);
    reader.State().regs[15] = kCodeBase + 28;
    std::atomic<bool> started{}, done{};
    bool writing = true;
    std::thread worker([&] {
        do {
            writing = writer.Run(4096).reason == StopReason::BudgetExhausted;
            started.store(true);
        } while (writing && !done.load());
    });
    while (!started.load())
        std::this_thread::yield();
    const auto result = reader.Run(1000000);
    done.store(true);
    worker.join();
    Check(writing && result.reason == StopReason::BudgetExhausted,
          std::string(exclusive_writer ? "STREX/LDR" : "STR/LDREX") + " concurrent word " +
              Hex(reader.State().regs[3]));
}

void ConcurrentExclusiveTest() {
    Machine m(DefaultBackend());
    m.Load({0xE1902F9F, 0xE2822001, 0xE1801F92, 0xE3510000, 0x1AFFFFFA, 0xE2533001, 0x1AFFFFF8, 0xEF000000});
    constexpr unsigned count = 20000;
    std::thread workers[4];
    bool ok[4]{};
    for (unsigned i = 0; i < 4; i++) {
        workers[i] = std::thread([&, i] {
            Cpu cpu(m.memory, nullptr, {.backend = i == 0 ? Backend::Reference : DefaultBackend()});
            auto& r = cpu.State().regs;
            r[0] = kDataBase;
            r[3] = count;
            r[15] = kCodeBase;
            ok[i] = cpu.Run(10000000).reason == StopReason::SupervisorCall;
        });
    }
    for (auto& t : workers)
        t.join();
    std::uint32_t value;
    std::memcpy(&value, m.low.data, 4);
    Check(ok[0] && ok[1] && ok[2] && ok[3] && value == 4 * count,
          "shared monitor atomic increments " + std::to_string(value));
}

void SamplingTests() {
    AddressSpace memory;
    try {
        Cpu cpu(memory, nullptr, {.profile_interval = 0});
        Check(false, "zero profile interval accepted");
    } catch (const std::invalid_argument&) {
    }
    if (!IsBackendAvailable(Backend::Arm64Threaded)) return;

    struct Hooks final : Host, InstructionSource {
        bool stopped = false;
        mutable bool late_fetch = false;

        bool Fetch(std::uint32_t pc, std::uint32_t& word) const noexcept override {
            if (stopped) late_fetch = true;
            if (pc != kCodeBase && pc != kCodeBase + 4) return false;
            word = pc == kCodeBase ? 0xE2800001 : 0xEF000000;  // add r0, #1; svc
            return true;
        }

        SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t) override {
            stopped = true;
            return SupervisorAction::Stop;
        }
    } hooks;

    Cpu cpu(memory, &hooks, {.backend = Backend::Arm64Threaded, .profile_interval = 1, .instructions = &hooks});
    for (unsigned i = 0; i < 32; ++i) {
        hooks.stopped = false;
        cpu.State().regs[15] = kCodeBase;
        const auto result = cpu.Run(1000);
        Check(hooks.stopped && result.reason == StopReason::SupervisorCall && result.executed == 2,
              "short function stops at SVC");
    }
    Check(!hooks.late_fetch && cpu.Stats().promotions != 0, "promote short functions only under mapping protection");
}

void ContractTests(Backend backend) {
    NeonTests(backend);
    ExclusiveTests(backend);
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
            {"ldrex", {0xE19D0F9F, 0xEF000000}, StopReason::SupervisorCall, 8, 0, 0},
            {"mrc", {0xEE1D0F70, 0xEF000000}, StopReason::SupervisorCall, 8, 0, 0},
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
            {"t ldrex", {0x0F00E85D, 0xDF00}, StopReason::SupervisorCall, 6, 0, 0, 0x30},
            {"t mrc", {0x0F70EE1D, 0xDF00}, StopReason::SupervisorCall, 6, 0, 0, 0x30},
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
        constexpr std::uint32_t kPage = 0x30000000;
        Pages pages(machine.arena, kPage, 0x2000);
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
                constexpr std::uint32_t kEnd = 0x40000000;  // the hook accepts only the word here
                Pages page(machine.arena, kEnd - 0x4000, 0x4000);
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
        Check(ok && stats.traces <= (adaptive ? 4 : 2) && (stats.promotions != 0) == adaptive,
              name + " repeated entry: traces " + std::to_string(stats.traces));
        // Short budgets must neither translate every address they stop at nor starve the profile. The first of the two
        // loops is not worth specialised handlers any more when the second one runs. adds; b start
        machine.Load({0xE2800001, 0xE2811001, 0xE2822001, 0xE2833001, 0xE2844001, 0xEAFFFFF9, 0xE2811001, 0xEAFFFFFD});
        const std::uint64_t before = stats.traces;
        for (const std::uint32_t start : {0U, 24U}) {
            machine.cpu.State().regs[15] = kCodeBase + start;
            for (int i = 0; i < 200; ++i)
                ok = ok && machine.cpu.Run(50001).reason == StopReason::BudgetExhausted;
        }
        Check(ok && stats.traces - before <= 5 && (!adaptive || stats.demotions >= 1),
              name + " short budgets: traces " + std::to_string(stats.traces - before) + " demotions " +
                  std::to_string(stats.demotions));
    }
    if (backend != Backend::Reference) {  // a fault when the arena is full must not leave stale indirect-branch entries
        AddressSpace memory;
        PageArena arena;
        memory.SetDirectBase(arena.Base());
        Pages code(arena, kCodeBase, 0x4000);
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
                     cpu.State().regs[1] == (target == kFirst ? 42U : 43U);
            }
            flushed = flushed || (full && cpu.Stats().flushes == 1);
            Check(ok, name + " stale jump cache after fault, " + std::to_string(count) + " traces");
        }
        Check(flushed, name + " stale jump cache: no flush between filling and checking");
    }
    {  // arena flush while running: many traces in a minimal cache
        AddressSpace memory;
        constexpr std::uint32_t kFunctions = 4096;
        PageArena arena;
        memory.SetDirectBase(arena.Base());
        Pages code(arena, kCodeBase, kFunctions * 8 + 0x1000);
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

// Random programs whose code changes in small pieces, of which only the changed bytes are reported. Must behave like a
// kernel that translates everything again before every run, because its memory has been mapped anew.
void PatchedDifferentialTest(std::uint64_t programs, bool thumb, bool vfp) {
    constexpr std::uint32_t kCacheSizes[] = {1U << 20, 1};  // the small one also runs full
    std::uint64_t patches = 0;
    std::uint64_t reused = 0;
    for (const Backend backend : kKernels) {
        if (!IsBackendAvailable(backend)) continue;
        for (const std::uint32_t cache : kCacheSizes) {
            Machine fresh(backend);
            Machine kernel(backend, nullptr, cache);
            // The guest must not change its code itself, because it would not report that.
            const auto map = [](Machine& machine) {
                (void)machine.memory.Map(GuestAddress{kCodeBase}, machine.code.data, machine.code.size,
                                         Permission::Read | Permission::Execute);
            };
            map(kernel);
            for (std::uint64_t seed = 1; seed <= programs && failures < 5; ++seed) {
                const test::Program program = test::MakeProgram(seed, thumb, vfp);
                const test::Program donor = test::MakeProgram(seed + 1'000'000, thumb, vfp);
                test::Random random(seed + 99);
                const auto size = static_cast<std::uint32_t>(std::min(program.code.size(), donor.code.size())) & ~1U;
                fresh.Load(program.code);
                kernel.Load(program.code);
                for (int step = 0; step < 24; ++step) {
                    if (step % 3 == 2) {
                        // A32 code changes by words, Thumb code by halfwords, which may split instructions.
                        const std::uint32_t unit = thumb ? 1 : 2;
                        const std::uint32_t first = random.Below(size / unit) * unit;
                        const std::uint32_t count = std::min((1 + random.Below(3)) * unit, size - first);
                        const auto& from = random.Below(3) == 0 ? program.code : donor.code;
                        for (Machine* machine : {&fresh, &kernel}) {
                            std::memcpy(machine->code.data + first * 2, from.data() + first, count * 2);
                            machine->cpu.InvalidateCode(GuestAddress{kCodeBase + first * 2}, count * 2);
                        }
                        ++patches;
                    }
                    map(fresh);
                    RunResult results[2];
                    for (Machine* machine : {&fresh, &kernel}) {
                        for (Pages* pages : {&machine->low, &machine->high})
                            std::memset(pages->data, static_cast<int>(seed), pages->size);
                        SetState(machine->cpu, program);
                        results[machine == &kernel ? 1 : 0] = machine->cpu.Run(3000);
                    }
                    const bool same = SameResult(results[0], results[1]) && SameState(fresh.cpu, kernel.cpu) &&
                                      std::memcmp(fresh.low.data, kernel.low.data, kernel.low.size) == 0 &&
                                      std::memcmp(fresh.high.data, kernel.high.data, kernel.high.size) == 0;
                    if (same) continue;
                    Check(false, std::string(BackendName(backend)) + " patched seed " + std::to_string(seed) +
                                     " step " + std::to_string(step) + " " + ProgramName(thumb, vfp));
                    break;
                }
            }
            reused += fresh.cpu.Stats().traces - std::min(kernel.cpu.Stats().traces, fresh.cpu.Stats().traces);
        }
    }
    Report(std::string("patched ") + ProgramName(thumb, vfp) + ": " + std::to_string(patches) + " patches, " +
           std::to_string(reused) + " traces not translated again");
}

// Changes code the guest is about to run, from a system call or from a device read.
class PatchingHost : public Host {
public:
    SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t immediate) override {
        if (immediate != 1) return SupervisorAction::Stop;
        Publish();
        return stops ? SupervisorAction::Stop : SupervisorAction::Continue;
    }

    bool ReadMemory(GuestAddress, std::uint32_t, std::uint32_t& value) override {
        value = 0;
        Publish();
        return true;
    }

    void Publish() {
        added = (added + 1) & 0x7F;
        expected += added;
        for (int i = 0; i < extra_ranges; ++i)
            machine->cpu.InvalidateCode(GuestAddress{kCodeBase + 0x3000 + static_cast<std::uint32_t>(i) * 256}, 4);
        machine->Patch(target, 0xE2800000U | added);  // add r0, r0, #added
    }

    Machine* machine = nullptr;
    std::uint32_t target = 0;
    std::uint32_t added = 0;
    std::uint32_t expected = 0;
    int extra_ranges = 0;
    bool stops = false;  // after each change, so that it takes effect in the next Run
};

void InvalidationTests(Backend backend) {
    const std::string name = BackendName(backend);
    const bool translates = backend != Backend::Reference;
    if (backend == Backend::Arm64Threaded) {
        Machine machine(backend);
        machine.Load({0xE2800001, 0xE2811001, 0xE2822001, 0xE2833001, 0xE2844001, 0xEAFFFFF9});
        machine.Patch(0x1000, 0xEF000000U);  // keep the arena alive across local invalidation
        auto& regs = machine.cpu.State().regs;
        regs[15] = kCodeBase + 0x1000;
        Check(machine.cpu.Run(1000).reason == StopReason::SupervisorCall, "unrelated SVC");
        regs[15] = kCodeBase;
        Check(machine.cpu.Run(6000).executed == 6000 && machine.cpu.Stats().promotions != 0,
              "promote before invalidation");
        machine.cpu.InvalidateCode(GuestAddress{kCodeBase}, 4);
        Check(machine.cpu.Run(60000).executed == 60000 && regs[0] == 11000 && machine.cpu.Stats().demotions == 0,
              "retired promotion does not demote the replacement at the same pc");
    }
    {  // traces that inline two functions, next to unrelated code that has to stay translated
        Machine machine(backend);
        const std::uint32_t f = 0x400;
        const std::uint32_t other = 0x1400;
        // r4 = 2000; loop: bl f; add r1, r1, #1; subs r4, r4, #1; bne loop; svc
        machine.Load({0xE3A04E7D, 0xEB0000FD, 0xE2811001, 0xE2544001, 0x1AFFFFFB, 0xEF000000});
        machine.Patch(f, 0xE2800001U);  // add r0, r0, #1; add r2, r2, #1; bx lr
        machine.Patch(f + 4, 0xE2822001U);
        machine.Patch(f + 8, 0xE12FFF1EU);
        machine.Patch(other, 0xE2800003U);  // add r0, r0, #3; add r2, r2, #3; svc
        machine.Patch(other + 4, 0xE2822003U);
        machine.Patch(other + 8, 0xEF000000U);
        const auto run = [&](std::uint32_t offset) {
            machine.cpu.State() = {};
            machine.cpu.State().regs[15] = kCodeBase + offset;
            return machine.cpu.Run(1'000'000).reason == StopReason::SupervisorCall;
        };
        const auto& regs = machine.cpu.State().regs;
        bool ok = run(other) && run(0) && regs[0] == 2000 && regs[1] == 2000;
        const CpuStats& stats = machine.cpu.Stats();
        const std::uint64_t flushes = stats.flushes;
        for (const std::uint32_t added : {2U, 5U, 9U}) {
            machine.Patch(f, 0xE2800000U | added);
            ok = ok && run(0) && regs[0] == 2000 * added && regs[1] == 2000 && regs[2] == 2000;
        }
        Check(ok, name + " patched callee");
        std::uint64_t traces = stats.traces;
        ok = run(other) && regs[0] == 3;
        Check(ok && stats.traces == traces && stats.flushes == flushes, name + " unrelated trace survives");
        machine.Patch(0x3000, 0xE1A00000U);  // not translated
        machine.cpu.InvalidateCode(GuestAddress{kCodeBase}, 0);
        machine.cpu.InvalidateCode(GuestAddress{0xFFFFFFFF}, ~std::size_t{0});
        traces = stats.traces;
        ok = run(0) && run(other);
        Check(ok && stats.traces == traces, name + " ranges without code");
        const std::uint32_t word = 0xE2800007;
        std::memcpy(machine.code.data + f, &word, 4);
        std::memcpy(machine.code.data + other, &word, 4);
        machine.cpu.InvalidateCode(GuestAddress{0}, ~std::size_t{0});
        ok = run(0) && regs[0] == 14000 && run(other) && regs[0] == 7;
        Check(ok && (!translates || stats.traces > traces), name + " whole address space");
    }
    {  // a 32-bit instruction across a page boundary, of which only the half behind it changes
        Machine machine(backend);
        machine.LoadThumb({});
        machine.Patch(0xFFC, std::uint16_t{0xBF00});  // nop; movw r0, #n; svc
        machine.Patch(0xFFE, std::uint16_t{0xF240});
        machine.Patch(0x1002, std::uint16_t{0xDF00});
        bool ok = true;
        for (std::uint16_t value = 1; value < 20; ++value) {
            machine.Patch(0x1000, value);
            machine.cpu.State().regs[15] = kCodeBase + 0xFFC;
            ok = ok && machine.cpu.Run(1000).reason == StopReason::SupervisorCall &&
                 machine.cpu.State().regs[0] == value;
        }
        Check(ok, name + " instruction across pages");
        // Same for a jump, whose trace has nothing else on the second page: b.w to one of several movs r0, #n; svc
        machine.Patch(0xFFE, std::uint16_t{0xF000});
        for (std::uint16_t i = 0; i < 8; ++i) {
            machine.Patch(0x1400 + i * 4U, static_cast<std::uint16_t>(0x2000 + i));
            machine.Patch(0x1402 + i * 4U, std::uint16_t{0xDF00});
        }
        for (std::uint16_t i = 0; i < 8; ++i) {
            machine.Patch(0x1000, static_cast<std::uint16_t>(0xB800 + (0x1400 - 0x1002) / 2 + i * 2));
            machine.cpu.State().regs[15] = kCodeBase + 0xFFC;
            ok = ok && machine.cpu.Run(1000).reason == StopReason::SupervisorCall && machine.cpu.State().regs[0] == i;
        }
        Check(ok, name + " jump across pages");
    }
    for (const std::uint32_t cache : {1U << 20, 1U}) {  // links and jump cache entries of traces that come and go
        Machine machine(backend, nullptr, cache);
        constexpr std::uint32_t kSources = 6;
        constexpr std::uint32_t kTarget = 0x1000;
        std::uint32_t source_value[kSources];
        std::uint32_t target_value = 1;
        const auto source = [](std::uint32_t i) { return 0x100 + i * 0x100; };
        machine.Load({0xE12FFF17});  // bx r7
        for (std::uint32_t i = 0; i < kSources; ++i) {
            source_value[i] = 1;
            const std::uint32_t at = source(i);
            machine.Patch(at, 0xE3A01001U);                                   // mov r1, #value
            machine.Patch(at + 4, 0xE2822001U);                               // add r2, r2, #1
            machine.Patch(at + 8, 0xE3550000U);                               // cmp r5, #0
            machine.Patch(at + 12, 0x1A000000U | ((kTarget - at - 20) / 4));  // bne target
            machine.Patch(at + 16, 0xEF000002U);
        }
        machine.Patch(kTarget, 0xE3A00001U);       // mov r0, #value
        machine.Patch(kTarget + 4, 0xE2822001U);   // add r2, r2, #1
        machine.Patch(kTarget + 8, 0xE2566001U);   // subs r6, r6, #1
        machine.Patch(kTarget + 12, 0x112FFF17U);  // bxne r7
        machine.Patch(kTarget + 16, 0xEF000001U);
        test::Random random(5);
        bool ok = true;
        std::uint64_t flushes = machine.cpu.Stats().flushes;
        for (int step = 0; step < 20000 && ok; ++step) {
            const std::uint32_t changed = random.Below(kSources + 4);
            const std::uint32_t value = random.Below(256);
            if (changed < kSources) {
                source_value[changed] = value;
                machine.Patch(source(changed), 0xE3A01000U | value);
            } else if (changed == kSources) {
                target_value = value;
                machine.Patch(kTarget, 0xE3A00000U | value);
            }
            const std::uint32_t used = random.Below(kSources);
            auto& state = machine.cpu.State();
            state = {};
            state.regs[5] = 1;
            state.regs[6] = 1 + random.Below(40);
            state.regs[7] = kCodeBase + source(used);
            state.regs[15] = random.Below(2) == 0 ? kCodeBase : kCodeBase + source(used);
            const std::uint32_t rounds = state.regs[6];
            const RunResult result = machine.cpu.Run(100000);
            ok = result.reason == StopReason::SupervisorCall && result.svc_immediate == 1 &&
                 state.regs[0] == target_value && state.regs[1] == source_value[used] && state.regs[2] == rounds * 2;
        }
        flushes = machine.cpu.Stats().flushes - flushes;
        Check(ok, name + " links of patched traces, cache " + std::to_string(cache));
        // While there are only a few traces, removing them can leave none, which counts as a flush.
        Check(!translates || (cache == 1 ? flushes > 10 : flushes < 10), name + " flushes " + std::to_string(flushes));
    }
    for (const int mode : {0, 1, 2}) {  // a hook changes the running trace, just ahead of the pc
        const bool device = mode == 1;
        for (const int extra : {0, 40}) {
            PatchingHost host;
            Machine machine(backend, &host);
            host.machine = &machine;
            host.target = 12;
            host.extra_ranges = extra;
            host.stops = mode == 2;
            // loop: svc #1 or ldr r3, [r2]; add r1, r1, #1; mov r5, r1; add r0, r0, #n; subs r4, r4, #1; bne loop; svc #2
            machine.Load({device ? 0xE5923000 : 0xEF000001, 0xE2811001, 0xE1A05001, 0xE2800000, 0xE2544001, 0x1AFFFFF9,
                          0xEF000002});
            auto& state = machine.cpu.State();
            state.regs[2] = 0x40000000;
            state.regs[4] = 1000;
            RunResult result;
            std::uint64_t executed = 0;
            do {
                result = machine.cpu.Run(100000);
                executed += result.executed;
            } while (result.reason == StopReason::SupervisorCall && result.svc_immediate == 1);
            Check(result.reason == StopReason::SupervisorCall && result.svc_immediate == 2 && executed == 6001 &&
                      state.regs[0] == host.expected && state.regs[1] == 1000,
                  name +
                      (device      ? " device"
                       : mode == 2 ? " stopping svc"
                                   : " svc") +
                      " hook patches the running trace, ranges " + std::to_string(extra) + ": " +
                      std::to_string(state.regs[0]));
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    FamilyTest();
    ReturnMetadataTest();
    SamplingTests();
    ConcurrentAlignedAccessTest(false);
    ConcurrentAlignedAccessTest(true);
    ConcurrentExclusiveTest();
    ContractTests(Backend::Reference);
    VfpContractTests(Backend::Reference);
    VfpEncodingTests(Backend::Reference);
    InvalidationTests(Backend::Reference);
    for (const Backend backend : kKernels) {
        if (!IsBackendAvailable(backend)) continue;
        ContractTests(backend);
        VfpContractTests(backend);
        VfpEncodingTests(backend);
        InvalidationTests(backend);
    }
    const std::uint64_t programs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 3000;
    NeonDifferential(programs);
    DuplicateAndLaneDifferential();
    NeonInScalarModes(programs);
    for (const bool vfp : {false, true}) {
        for (const bool thumb : {false, true}) {
            DifferentialTest(programs, thumb, vfp);
            PatchedDifferentialTest(programs / 6, thumb, vfp);
        }
    }
    Report(failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
