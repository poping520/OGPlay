#pragma once

#include "fastarm/address_space.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace fastarm {

struct CpuState {
    std::array<std::uint32_t, 16> regs{};  // regs[15] is the address of the next instruction; bit 0 is ignored
    // NZCV 31:28, Q 27, ITSTATE 26:25 and 15:10, GE 19:16, T 5 (Thumb); the remaining bits are only stored. ITSTATE is
    // cleared for A32 code.
    std::uint32_t cpsr = 0x10;
    std::uint32_t thread_pointer = 0;  // TPIDRURO
};

// S, D and Q registers name the same storage: S<n> is regs[n], D<n> is regs[2n] (low half) and regs[2n + 1].
struct VfpState {
    alignas(16) std::array<std::uint32_t, 64> regs{};
    std::uint32_t fpscr = 0;  // exception traps do not exist, their bits are ignored
};

enum class StopReason : std::uint8_t {
    BudgetExhausted,
    SupervisorCall,          // SupervisorAction::Stop; pc is after the SVC
    MemoryFault,             // pc is the faulting instruction, registers are unchanged by it
    FetchFault,              // the instruction at pc is not entirely mapped executable, or misaligned
    Breakpoint,              // BKPT; pc is the instruction, svc_immediate its 16-bit operand
    UnsupportedInstruction,  // pc is the instruction
    HaltRequested,
};

enum class AccessType : std::uint8_t { Read, Write };

struct RunResult {
    StopReason reason = StopReason::BudgetExhausted;
    std::uint64_t executed = 0;  // retired guest instructions, including IT and those whose condition failed
    GuestAddress fault_address{};
    AccessType fault_access = AccessType::Read;
    std::uint32_t svc_immediate = 0;
    std::uint32_t instruction = 0;  // original encoding for a trap or data fault
};

enum class SupervisorAction : std::uint8_t { Continue, Stop };

// Optional embedder hooks. Called on the running thread, outside the fast path, with the floating-point control register
// the embedder called Run with.
class Host {
public:
    virtual ~Host() = default;

    // The hook may modify the state, including pc (already advanced past the SVC).
    virtual SupervisorAction OnSupervisorCall(CpuState&, std::uint32_t) { return SupervisorAction::Stop; }

    // Accesses with no direct page mapping; false raises MemoryFault. size is 1, 2 or 4.
    virtual bool ReadMemory(GuestAddress, std::uint32_t /*size*/, std::uint32_t& /*value*/) { return false; }

    // Naturally aligned, size 1/2/4/8. Return false for an access fault. CompareExchange must be one
    // atomic read-modify-write against ordinary direct writes too. On success, report a mismatch in exchanged.
    virtual bool ReadExclusive(GuestAddress, std::uint32_t, std::uint64_t&) { return false; }

    virtual bool CompareExchange(GuestAddress, std::uint32_t, std::uint64_t, std::uint64_t, bool& exchanged) {
        exchanged = false;
        return false;
    }

    // A store of several words asks for the words without a mapping first and writes the mapped ones only if all were
    // accepted. What the hook did for words before a refused one is not undone.
    virtual bool WriteMemory(GuestAddress, std::uint32_t /*size*/, std::uint32_t /*value*/) { return false; }
};

enum class Backend : std::uint8_t {
    Reference,      // decodes and executes one instruction at a time; correctness oracle
    ComputedGoto,   // C++ computed goto (switch on MSVC), guest registers in memory
    TailCall,       // portable C++, musttail handlers, guest registers in memory
    Arm64Threaded,  // AArch64 assembly, guest registers and flags pinned to the host's
};

[[nodiscard]] bool IsBackendAvailable(Backend backend) noexcept;
[[nodiscard]] Backend DefaultBackend() noexcept;
[[nodiscard]] const char* BackendName(Backend backend) noexcept;

struct CpuOptions {
    Backend backend = DefaultBackend();
    // 8 bytes per op, plus 12 bytes of cold side data; the host commits the memory as it is used.
    std::uint32_t code_cache_ops = 1U << 20;
    // Approximate instructions between samples for choosing a trace form. Zero throws std::invalid_argument.
    std::uint32_t profile_interval = 16384;
    const InstructionSource* instructions = nullptr;  // defaults to the shared AddressSpace
    bool integer_divide = false;                      // optional ARMv7 SDIV/UDIV extension
    // Optional register-only alternative to Host::OnSupervisorCall. Use the borrowed
    // registers (including the advanced, untagged PC) instead of Cpu::State inside it.
    SupervisorAction (*register_svc)(Host&, std::span<std::uint32_t, 16>, std::uint32_t cpsr,
                                     std::uint32_t immediate) = nullptr;
};

struct CpuStats {
    std::uint64_t traces = 0;
    std::uint64_t translated_instructions = 0;
    std::uint64_t translated_ops = 0;
    std::uint64_t promotions = 0;  // traces that got specialised handlers because they run often
    std::uint64_t demotions = 0;   // of those, back in compact form
    std::uint64_t flushes = 0;
    std::uint64_t link_exits = 0;
    std::uint64_t indirect_misses = 0;
    std::uint64_t slow_executions = 0;
    std::uint64_t translated_bytes = 0;  // generated trace code, excluding shared stubs
};

// One guest thread. Not thread safe except RequestHalt().
class Cpu {
public:
    explicit Cpu(AddressSpace& memory, Host* host = nullptr, CpuOptions options = {});
    ~Cpu();
    Cpu(const Cpu&) = delete;
    Cpu& operator=(const Cpu&) = delete;

    [[nodiscard]] CpuState& State() noexcept;

    // The live registers, not a copy. Valid outside of Run and inside Host hooks, which may change them.
    [[nodiscard]] VfpState& Vfp() noexcept;

    // Executes at most `budget` instructions (exactly `budget` unless another stop reason comes first).
    RunResult Run(std::uint64_t budget);

    // The guest changed code in this range. Allowed inside Host hooks.
    void InvalidateCode(GuestAddress start, std::size_t size);

    // Discard the local reservation on a guest context switch. A budget boundary alone preserves it.
    void ClearExclusive() noexcept;

    // Any thread. The current or next Run returns HaltRequested within a bounded number of instructions.
    void RequestHalt() noexcept;

    [[nodiscard]] const CpuStats& Stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fastarm
