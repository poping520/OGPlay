#pragma once

// Layout shared by the C++ and assembly kernels. Offsets are checked by static_assert below.
#define FA_MONITOR_BITS 12
#define FA_CTX_REGS 0
#define FA_CTX_BATCH_TEMP 64
#define FA_CTX_BATCH_ONES 68
#define FA_CTX_NZCV 72
#define FA_CTX_EXIT 76
#define FA_CTX_EPOCH 136
#define FA_CTX_FRESH 140
#define FA_CTX_BUDGET 80
#define FA_CTX_READ_TABLE 88
#define FA_CTX_WRITE_TABLE 96
#define FA_CTX_JUMP_CACHE 104
#define FA_CTX_IP 120
#define FA_CTX_TEMP 128
#define FA_CTX_FPSCR_NZCV 144
#define FA_CTX_LITERAL_BASE 148
#define FA_CTX_VFP_ACTIVE 152
#define FA_CTX_THREAD_POINTER 228
#define FA_CTX_MONITOR 608
#define FA_CTX_VERSION 616
#define FA_CTX_EXPECTED 624
#define FA_CTX_ADDRESS 632
#define FA_CTX_SIZE 636
#define FA_CTX_VFP 304
#define FA_CTX_FPSCR (FA_CTX_VFP + 256)
#define FA_CTX_VFP_ZERO (FA_CTX_VFP + 272)
#define FA_CTX_HOST_FPCR (FA_CTX_VFP + 280)
#define FA_CTX_HOST_FPSR (FA_CTX_VFP + 288)
#define FA_CTX_VFP_RESULT (FA_CTX_VFP + 296)

#define FA_EXIT_BUDGET 0
#define FA_EXIT_LINK 1
#define FA_EXIT_INDIRECT 2
#define FA_EXIT_STOP 3
#define FA_EXIT_PROMOTE 4
#define FA_EXIT_GUARD 5  // as FA_EXIT_INDIRECT, but flags have to be recovered first

// Bit in the upper half of a guard's count slot: the trace dropped flags that matter if the guard fails.
#define FA_GUARD_STALE 1

#define FA_JUMP_CACHE_BITS 14
// Distance at which high pc bits are mixed into the index, so that code at aligned addresses does not collide.
#define FA_JUMP_CACHE_FOLD 6

// Most elements in a batch; a branch element may follow if there are fewer.
#define FA_BATCH_MAX 5
// Most registers in a block transfer.
#define FA_BLOCK_MAX 16

// Bit 0 of a branch distance or JumpEntry::entry: the target is in compact form, whose visits are counted.
// The epoch advances after FA_EPOCH_INSTRUCTIONS of compact code that had not run in it yet, so it measures the
// working set. Traces that would use the same sequence of specialised handlers count as the same code, because that is
// what they are to the host's branch prediction; they share a record slot that holds the epoch of the last visit. A
// trace whose record was visited in the same or the previous epoch 2^FA_VISIT_BITS times is promoted.
#define FA_EPOCH_INSTRUCTIONS 8192
#define FA_VISIT_BITS 3

// Operands of VFP ops are indices from the start of the context in units of their size. Most elements in a VFP group,
// see VFP_TREE in kernel_arm64.S. Three instead of two in single precision cost 900 KB for 1-3%.
#define FA_VFP_DEPTH_S 2
#define FA_VFP_DEPTH_D 2
// Most words in a VFP block transfer.
#define FA_VFP_BLOCK_MAX 32

// Bytes in front of the check in VFP_ENVIRONMENT, see kernel_arm64.S. The check has 4 more.
#define FA_VFP_PADDING 12

#ifndef __ASSEMBLER__

#include "fastarm/cpu.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace fastarm {

// Direct-mapped pc -> trace entry. A tag that does not belong to its slot marks an empty entry.
struct JumpEntry {
    std::uint32_t pc;     // as in Decoded::pc, so A32 and Thumb code at the same place are different targets
    std::uint32_t entry;  // byte offset of the header slot from the jump cache, bit 0 set for compact traces
};

inline constexpr std::uint32_t kJumpCacheSize = 1U << FA_JUMP_CACHE_BITS;

// The assembly kernel has its own copy.
constexpr std::uint32_t JumpSlot(std::uint32_t pc) {
    return ((pc ^ (pc >> FA_JUMP_CACHE_FOLD)) >> 1) & ((1U << FA_JUMP_CACHE_BITS) - 1);
}

struct Reservation {
    std::atomic<std::uint64_t>* versions = nullptr;
    std::uint64_t version = 0;
    std::uint64_t value = 0;
    GuestAddress address{};
    std::uint32_t size = 0;  // zero means no reservation
};

struct Context {
    std::uint32_t regs[16];  // [15] is valid only outside the kernels and has the format of Decoded::pc
    std::uint32_t batch_temp;
    std::uint32_t batch_ones = ~0U;
    std::uint32_t nzcv;   // full CPSR except T; ITSTATE is zero inside the kernels, which only touch bits 31:28
    std::uint32_t exit;   // set by the kernel; on entry, whether the trace at ip is in compact form
    std::int64_t budget;  // remaining instructions; a trace may overshoot by at most its length
    const std::uintptr_t* read_table;
    const std::uintptr_t* write_table;
    JumpEntry* jump_cache;
    std::uint64_t* ops;       // behind the jump cache in the same block
    std::uint64_t* ip;        // the op *before* the next one to execute
    std::uint64_t temp;       // unresolved target for FA_EXIT_INDIRECT
    std::uint32_t epoch = 2;  // see FA_EPOCH_INSTRUCTIONS; record slots start with epoch 0
    std::int32_t fresh = FA_EPOCH_INSTRUCTIONS;
    std::uint32_t fpscr_nzcv = 0;  // these bits of VfpState::fpscr are only up to date where the embedder can see them
    std::uint32_t literal_base = 0;  // base address of pc-relative VFP loads
    std::uint64_t vfp_active = 0;    // the assembly kernel runs and FPCR and FPSR are those of the guest, see HookScope

    // Of Cpu::Impl, which uses them in every Run: in front of the register file they are in reach of short offsets. The
    // registers are copied by vector instructions, which makes a short Run 6% slower if they are not aligned.
    alignas(16) CpuState state{};
    RunResult result{};
    std::uint64_t generation = 0;
    std::uint64_t since_review = 0;  // instructions run by the kernel
    std::uint32_t reviews = 0;
    std::uint32_t resume_pc = 0;  // where the last budget ended
    std::uint32_t entry = 0;      // of the trace found by the last Enter
    bool running = false;
    bool stopped = false;
    bool integer_divide = false;
    std::size_t range_count = 0;

    VfpState vfp;
    double vfp_zero = 0;
    std::uint64_t host_fpcr = 0;  // while vfp_active
    std::uint64_t host_fpsr = 0;
    std::uint32_t vfp_result[2] = {};  // register of the last VLDR or VSTR in the reference interpreter
    Reservation exclusive;
};

static_assert(offsetof(Context, state) + offsetof(CpuState, thread_pointer) == FA_CTX_THREAD_POINTER);
static_assert(offsetof(Context, exclusive) + offsetof(Reservation, versions) == FA_CTX_MONITOR);
static_assert(offsetof(Context, exclusive) + offsetof(Reservation, version) == FA_CTX_VERSION);
static_assert(offsetof(Context, exclusive) + offsetof(Reservation, value) == FA_CTX_EXPECTED);
static_assert(offsetof(Context, exclusive) + offsetof(Reservation, address) == FA_CTX_ADDRESS);
static_assert(offsetof(Context, exclusive) + offsetof(Reservation, size) == FA_CTX_SIZE);
static_assert(offsetof(Context, regs) == FA_CTX_REGS);
static_assert(offsetof(Context, batch_temp) == FA_CTX_BATCH_TEMP);
static_assert(offsetof(Context, batch_ones) == FA_CTX_BATCH_ONES);
static_assert(offsetof(Context, epoch) == FA_CTX_EPOCH);
static_assert(offsetof(Context, fresh) == FA_CTX_FRESH);
static_assert(offsetof(Context, nzcv) == FA_CTX_NZCV);
static_assert(offsetof(Context, exit) == FA_CTX_EXIT);
static_assert(offsetof(Context, budget) == FA_CTX_BUDGET);
static_assert(offsetof(Context, read_table) == FA_CTX_READ_TABLE);
static_assert(offsetof(Context, write_table) == FA_CTX_WRITE_TABLE);
static_assert(offsetof(Context, jump_cache) == FA_CTX_JUMP_CACHE);
static_assert(offsetof(Context, ip) == FA_CTX_IP);
static_assert(offsetof(Context, temp) == FA_CTX_TEMP);
static_assert(offsetof(Context, fpscr_nzcv) == FA_CTX_FPSCR_NZCV);
static_assert(offsetof(Context, literal_base) == FA_CTX_LITERAL_BASE);
static_assert(offsetof(Context, vfp) + offsetof(VfpState, regs) == FA_CTX_VFP);
static_assert(offsetof(Context, vfp) + offsetof(VfpState, fpscr) == FA_CTX_FPSCR);
static_assert(offsetof(Context, vfp_zero) == FA_CTX_VFP_ZERO);
static_assert(offsetof(Context, host_fpcr) == FA_CTX_HOST_FPCR);
static_assert(offsetof(Context, host_fpsr) == FA_CTX_HOST_FPSR);
static_assert(offsetof(Context, vfp_result) == FA_CTX_VFP_RESULT);
static_assert(offsetof(Context, vfp_active) == FA_CTX_VFP_ACTIVE);

}  // namespace fastarm

// Executes the whole guest instruction that owns `op` with the reference interpreter. Returns the op before the
// next one to run, or null when the kernel must leave with FA_EXIT_STOP.
extern "C" std::uint64_t* fastarm_slow_exec(fastarm::Context* context, std::uint64_t* op);

// Executes a register-only instruction. False when it is not supported; nothing has changed then.
extern "C" bool fastarm_helper_exec(fastarm::Context* context, std::uint32_t insn);

#endif
