#pragma once

// Layout shared by the C++ and assembly kernels. Offsets are checked by static_assert below.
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
#define FA_CTX_OPS 112
#define FA_CTX_IP 120
#define FA_CTX_TEMP 128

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

#ifndef __ASSEMBLER__

#include <cstddef>
#include <cstdint>

namespace fastarm {

// Direct-mapped pc -> trace entry. A tag that does not belong to its slot marks an empty entry.
struct JumpEntry {
    std::uint32_t pc;     // as in Decoded::pc, so A32 and Thumb code at the same place are different targets
    std::uint32_t entry;  // byte offset of the header slot from the op arena, bit 0 set for compact traces
};

// The assembly kernel has its own copy.
constexpr std::uint32_t JumpSlot(std::uint32_t pc) {
    return ((pc ^ (pc >> FA_JUMP_CACHE_FOLD)) >> 1) & ((1U << FA_JUMP_CACHE_BITS) - 1);
}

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
    std::uint64_t* ops;
    std::uint64_t* ip;        // the op *before* the next one to execute
    std::uint64_t temp;       // unresolved target for FA_EXIT_INDIRECT
    std::uint32_t epoch = 2;  // see FA_EPOCH_INSTRUCTIONS; record slots start with epoch 0
    std::int32_t fresh = FA_EPOCH_INSTRUCTIONS;
};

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
static_assert(offsetof(Context, ops) == FA_CTX_OPS);
static_assert(offsetof(Context, ip) == FA_CTX_IP);
static_assert(offsetof(Context, temp) == FA_CTX_TEMP);

}  // namespace fastarm

// Executes the whole guest instruction that owns `op` with the reference interpreter. Returns the op before the
// next one to run, or null when the kernel must leave with FA_EXIT_STOP.
extern "C" std::uint64_t* fastarm_slow_exec(fastarm::Context* context, std::uint64_t* op);

// Executes a register-only instruction. False when it is not supported; nothing has changed then.
extern "C" bool fastarm_helper_exec(fastarm::Context* context, std::uint32_t insn);

#endif
