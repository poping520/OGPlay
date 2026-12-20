// Threaded kernel with guest state pinned to host registers.
//
// Handlers are specialised at build time for every register operand combination, so a guest ALU instruction runs
// as the matching host instruction plus a dispatch. Each family is an array of equally sized handlers; the encoder
// computes an address from the operands, so there is no pointer table (fastarm_tests checks the sizes). No code is generated at run time.
//
//   w0-w14   guest r0-r14          x15  T (temporary; 64-bit for products and host pointers)
//   NZCV     guest flags: no handler may clobber them, hence eor/cbnz instead of cmp
//   w16/w17  entry: handler offset / imm of the current op; scratch afterwards
//   x19      current op            x20  handler base        x21  remaining budget
//   x22/x23  read / write table    x24  jump cache, ops     x25  Context
//   x26/x30  scratch               x27  Context::vfp_active x28  header of the running trace
//   v0-v5    scratch; the guest's VFP registers stay in Context. v0 also keeps the result of a VFP op for the next one.
//   FPCR     the guest's modes, FPSR its cumulative flags since fa_vfp_start, both only if x27 is not zero. A handler that
//            depends on them starts with VFP_ENVIRONMENT or SIMD_ENV, all others leave them alone.
//   x18      reserved by the platform
//
// Guest registers always have zero upper halves.

#include "context.h"

#if defined(__APPLE__)
#define SYMBOL(name) _##name
#define CONST_SECTION .pushsection __TEXT, __const
#else
#define SYMBOL(name) name
#define CONST_SECTION .pushsection .rodata
#endif

    .text

// Offsets and sizes of every family, in op order.
    .p2align 3
    .globl SYMBOL(fastarm_arm64_families)
SYMBOL(fastarm_arm64_families):
#define FASTARM_OP(name, arity) .long fa_##name - fa_base, fa_##name##_end - fa_##name
#define FASTARM_FUSED_OP(name, arity) FASTARM_OP(name, arity)
#include "micro_ops.def"
#undef FASTARM_OP

.macro NEXT
    ldp     w16, w17, [x19, #8]!
    add     x16, x20, x16
    br      x16
.endm

.macro NEXT_AFTER_SLOT
    ldp     w16, w17, [x19, #16]!
    add     x16, x20, x16
    br      x16
.endm

// ---- Operand loops -------------------------------------------------------------------------------------------

.macro FAMILY3 name, body, x, y
    .p2align 4
fa_\name:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp b, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp c, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    \body \a, \b, \c, \x, \y
    .p2align 4
    .endr
    .endr
    .endr
fa_\name\()_end:
.endm

.macro FAMILY2 name, body, x, y, z, u
    .p2align 4
fa_\name:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp b, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    \body \a, \b, \x, \y, \z, \u
    .p2align 4
    .endr
    .endr
fa_\name\()_end:
.endm

.macro FAMILY1 name, body, x, y
    .p2align 4
fa_\name:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    \body \a, \x, \y
    .p2align 4
    .endr
fa_\name\()_end:
.endm

.macro FAMILY_CC name, body
    .p2align 4
fa_\name:
    .irp cc, eq,ne,cs,cc,mi,pl,vs,vc,hi,ls,ge,lt,gt,le,al,nv
    \body \cc
    .p2align 4
    .endr
fa_\name\()_end:
.endm

.macro FAMILY0 name, body
    .p2align 4
fa_\name:
    \body
    .p2align 4
fa_\name\()_end:
.endm

// ---- Data processing -----------------------------------------------------------------------------------------

.macro ALU3 a, b, c, insn, unused
    \insn   w\a, w\b, w\c
    NEXT
.endm

.macro ALUI a, b, insn, u0, u1, u2
    \insn   w\a, w\b, w17
    NEXT
.endm

.macro ALUI_REVERSED a, b, insn, u0, u1, u2
    \insn   w\a, w17, w\b
    NEXT
.endm

.macro UNARY a, b, insn, u0, u1, u2
    \insn   w\a, w\b
    NEXT
.endm

.macro REVSH_BODY a, b, u0, u1, u2, u3
    rev     w16, w\b
    asr     w\a, w16, #16
    NEXT
.endm

.macro RRX_BODY a, b, u0, u1, u2, u3
    cset    w16, cs
    lsr     w17, w\b, #1
    orr     w\a, w17, w16, lsl #31
    NEXT
.endm

// Amounts of 32 and more need care: host variable shifts are modulo 32.
.macro SHIFT_ZERO a, b, insn, u0, u1, u2
    and     w17, w\b, #0xff
    \insn   w15, w\a, w17
    lsr     w17, w17, #5
    cbz     w17, 1f
    mov     w15, wzr
1:  NEXT
.endm

.macro SHIFT_SIGN a, b, u0, u1, u2, u3
    and     w17, w\b, #0xff
    lsr     w16, w17, #5
    cbz     w16, 1f
    mov     w17, #31
1:  asr     w15, w\a, w17
    NEXT
.endm

.macro SHIFT_ROTATE a, b, u0, u1, u2, u3
    ror     w15, w\a, w\b
    NEXT
.endm

.macro CARRY a, b, insn, u0, u1, u2
    \insn   w\a, w\b, w15
    NEXT
.endm

.macro CARRY_REVERSED a, b, insn, u0, u1, u2
    \insn   w\a, w15, w\b
    NEXT
.endm

.macro SHIFTED_ADD a, b, insn, u0, u1, u2
    lsl     w16, w\b, w17
    \insn   w15, w\a, w16
    NEXT
.endm

.macro MULL a, b, insn, u0, u1, u2
    \insn   x15, w\a, w\b
    NEXT
.endm

.macro SPLIT_BODY a, b, u0, u1, u2, u3
    mov     w\a, w15
    lsr     x\b, x15, #32
    NEXT
.endm

.macro ACCSPLIT_BODY a, b, u0, u1, u2, u3
    orr     x16, x\a, x\b, lsl #32
    add     x15, x15, x16
    mov     w\a, w15
    lsr     x\b, x15, #32
    NEXT
.endm

.macro FIELD a, b, insn, u0, u1, u2
    lsl     w16, w\b, w17
    lsr     w17, w17, #8
    \insn   w\a, w16, w17
    NEXT
.endm

.macro ALU3_SHIFTED a, b, c, insn, shift
    \shift  w16, w\c, w17
    \insn   w\a, w\b, w16
    NEXT
.endm

.macro MLA_BODY a, b, c, u0, u1
    madd    w\a, w\b, w\c, w\a
    NEXT
.endm

.macro MOVI_BODY a, u0, u1
    mov     w\a, w17
    NEXT
.endm

.macro NZ_BODY a, u0, u1
    mrs     x16, nzcv
    tst     w\a, w\a
    mrs     x17, nzcv
    and     w16, w16, #0x30000000
    orr     w16, w16, w17
    msr     nzcv, x16
    NEXT
.endm

.macro NZ0_BODY a, u0, u1
    tst     w\a, w\a
    NEXT
.endm

.macro TSTI_BODY a, u0, u1
    mrs     x16, nzcv
    tst     w\a, w17
    mrs     x17, nzcv
    and     w16, w16, #0x30000000
    orr     w16, w16, w17
    msr     nzcv, x16
    NEXT
.endm

.macro TSTI0_BODY a, u0, u1
    tst     w\a, w17
    NEXT
.endm

.macro SETC_BODY a, u0, u1
    mrs     x16, nzcv
    lsr     w17, w\a, w17
    bfi     w16, w17, #29, #1
    msr     nzcv, x16
    NEXT
.endm

.macro SETCI_BODY
    mrs     x16, nzcv
    bfi     w16, w17, #29, #1
    msr     nzcv, x16
    NEXT
.endm

// ---- Memory --------------------------------------------------------------------------------------------------

// w17 = address; leaves the page bias in x16. `align` is the natural alignment mask, 0 for bytes.
.macro TRANSLATE address, table, align
    lsr     w16, \address, #12
    ldr     x16, [\table, x16, lsl #3]
    .if \align
    and     w26, \address, #\align
    .endif
    cbz     x16, 9f
    .if \align
    cbnz    w26, 9f
    .endif
.endm

.macro SLOW_TAIL
    NEXT
9:  b       fa_slow
.endm

// The upper half of the index is zero, so a 64-bit rotation shifts it either way.
.macro MEM_R a, b, c, insn, pair
    ror     x17, x\c, x17
    add     w17, w\b, w17
    \pair
    \insn   w\a, [x16, x17]
    SLOW_TAIL
.endm

.macro MEM_I a, b, insn, table, align, u0
    add     w17, w\b, w17
    TRANSLATE w17, \table, \align
    \insn   w\a, [x16, x17]
    SLOW_TAIL
.endm

.macro MEM_POST a, b, insn, table, align, u0
    TRANSLATE w\b, \table, \align
    \insn   w\a, [x16, x\b]
    add     w\b, w\b, w17
    SLOW_TAIL
.endm

.macro MEM_PRE a, b, insn, table, align, u0
    add     w17, w\b, w17
    TRANSLATE w17, \table, \align
    \insn   w\a, [x16, x17]
    mov     w\b, w17
    SLOW_TAIL
.endm

.macro READ_WORD
    TRANSLATE w17, x22, 3
.endm
.macro READ_HALF
    TRANSLATE w17, x22, 1
.endm
.macro WRITE_HALF
    TRANSLATE w17, x23, 1
.endm
.macro READ_BYTE
    TRANSLATE w17, x22, 0
.endm
.macro WRITE_WORD
    TRANSLATE w17, x23, 3
.endm

.macro GROUP_BODY a, table, u0
    add     w26, w\a, w17, sxth
    lsr     w16, w26, #12
    ldr     x16, [\table, x16, lsl #3]
    add     w17, w26, w17, lsr #16
    eor     w17, w17, w26
    and     w15, w26, #3
    orr     w17, w15, w17, lsr #12
    cbz     x16, 9f
    cbnz    w17, 9f
    add     x15, x16, x26
    SLOW_TAIL
.endm

// Equal or T operands never occur and are not encodable with writeback.
.macro PAIR a, b, insn, u0, u1, u2
    .if (\a == \b) || (\a == 15) || (\b == 15)
    brk     #1
    .else
    \insn   w\a, w\b, [x15], #8
    .endif
    NEXT
.endm

.macro ONE a, insn, u0
    .if \a == 15
    \insn   w15, [x15]
    .else
    \insn   w\a, [x15], #4
    .endif
    NEXT
.endm

// ---- Control flow --------------------------------------------------------------------------------------------

// Jump to the guest address in x15 after charging x17 instructions.
.macro INDIRECT
    eor     w16, w15, w15, lsr #FA_JUMP_CACHE_FOLD
    ubfx    x16, x16, #1, #FA_JUMP_CACHE_BITS
    sub     x21, x21, x17
    ldr     x16, [x24, x16, lsl #3]
    eor     w26, w16, w15
    cbnz    w26, 8f
    add     x19, x24, x16, lsr #32
    orr     x26, x21, x19, lsl #63
    mov     x28, x19
    tbnz    x26, #63, 9f
    NEXT
8:  b       fa_exit_indirect
9:  b       fa_enter_slow
.endm

.macro BXR_BODY a, u0, u1
    mov     w15, w\a
    INDIRECT
.endm

.macro GUARD_BODY a, u0, u1
    eor     w16, w\a, w17
    cbnz    w16, 1f
    NEXT_AFTER_SLOT
1:  mov     w15, w\a
    b       fa_guard_failed
.endm

.macro SKIP_BODY cc
    b.\cc   1f
    add     x19, x19, x17
    NEXT
1:  NEXT
.endm

.macro TAKE_BRANCH
    ldp     w16, w17, [x19, #8]
    sub     x21, x21, x16
    add     x19, x19, w17, sxtw
    orr     x26, x21, x19, lsl #63
    mov     x28, x19
    tbnz    x26, #63, 9f
    NEXT
9:  b       fa_enter_slow
.endm

.macro CBZ_BODY a, insn, u0
    \insn   w\a, 1f
    NEXT_AFTER_SLOT
1:  TAKE_BRANCH
.endm

.macro BCC_BODY cc
    b.\cc   1f
    NEXT_AFTER_SLOT
1:  TAKE_BRANCH
.endm

// The op pointer is a dependency chain through the whole program. Loading a branch distance costs it a load
// latency on every iteration; restarting from x28 cuts the chain, so iterations overlap out of order.
.macro TAKE_LOOP
    ldr     w16, [x19, #8]
    mov     x19, x28
    sub     x21, x21, x16
    tbnz    x21, #63, 9f
    NEXT
9:  b       fa_exit_budget
.endm

.macro LOOP_BODY cc
    b.\cc   1f
    NEXT_AFTER_SLOT
1:  TAKE_LOOP
.endm

.macro CMPI_BCC_BODY a, cc, branch
    cmp     w\a, w17
    \branch \cc
.endm

.macro SUBSI_BCC_BODY a, cc, branch
    subs    w\a, w\a, w17
    \branch \cc
.endm

// Only for conditions on N and Z: the branch resolves on the host flags, before C and V are merged back.
.macro TSTI_BCC_BODY a, cc, take
    mrs     x16, nzcv
    tst     w\a, w17
    mrs     x17, nzcv
    and     w16, w16, #0x30000000
    orr     w16, w16, w17
    b.\cc   1f
    msr     nzcv, x16
    NEXT_AFTER_SLOT
1:  msr     nzcv, x16
    \take
.endm

.macro CMP_BCC_FAMILY name, branch
    .p2align 4
fa_\name:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp b, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp cc, eq,ne,cs,cc,mi,pl,vs,vc,hi,ls,ge,lt,gt,le,al,nv
    cmp     w\a, w\b
    \branch \cc
    .p2align 4
    .endr
    .endr
    .endr
fa_\name\()_end:
.endm

.macro FAMILY_ACC name, body, x
    .p2align 4
fa_\name:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp cc, eq,ne,cs,cc,mi,pl,vs,vc,hi,ls,ge,lt,gt,le,al,nv
    \body \a, \cc, \x
    .p2align 4
    .endr
    .endr
fa_\name\()_end:
.endm

// Same checks as GROUP_BODY with w26 = lowest address and w17 = size.
.macro GROUP_WRITEBACK a, table, down
    .if \down
    sub     w26, w\a, w17
    .else
    mov     w26, w\a
    .endif
    lsr     w16, w26, #12
    ldr     x16, [\table, x16, lsl #3]
    sub     w15, w17, #4
    add     w15, w26, w15
    eor     w15, w15, w26
    lsr     w15, w15, #12
    bfi     w15, w26, #20, #2
    cbz     x16, 9f
    cbnz    w15, 9f
    add     x15, x16, x26
    .if \down
    mov     w\a, w26
    .else
    add     w\a, w\a, w17
    .endif
.endm

.macro GROUP_WRITEBACK_BODY a, table, down
    GROUP_WRITEBACK \a, \table, \down
    SLOW_TAIL
.endm

.macro LDR1_BXR_BODY
    ldr     w15, [x15]
    INDIRECT
.endm

.macro LDR1_GUARD_BODY
    ldr     w15, [x15]
    eor     w16, w15, w17
    cbnz    w16, 1f
    NEXT_AFTER_SLOT
1:  b       fa_guard_failed
.endm

.macro MOVT_BODY a, u0, u1
    bfi     w\a, w17, #16, #16
    NEXT
.endm

.macro LDR_A_BODY a, u0, u1
    TRANSLATE w17, x22, 3
    ldr     w\a, [x16, x17]
    SLOW_TAIL
.endm

.macro JUMP_TABLE_BODY a, b, u0, u1, u2, u3
    ror     x17, x\b, x17
    add     w17, w\a, w17
    TRANSLATE w17, x22, 3
    ldr     w15, [x16, x17]
    ldr     w17, [x19, #4]
    lsr     w17, w17, #8
    b       fa_indirect
9:  b       fa_slow
.endm

// The handler has the table address as a constant and may therefore assume a Thumb target.
.macro TABLE_BRANCH_BODY a, insn, shift
    mov     w26, w17
    add     w17, w17, w\a, lsl #\shift
    lsr     w16, w17, #12
    ldr     x16, [x22, x16, lsl #3]
    cbz     x16, 9f
    \insn   w15, [x16, x17]
    ldr     w17, [x19, #8]
    add     w15, w26, w15, lsl #1
    orr     w15, w15, #1
    b       fa_indirect
9:  b       fa_slow
.endm

// sp, T and equal registers are not encodable.
.macro SP_PAIR_BODY a, b, table, insn, down, u0
    GROUP_WRITEBACK 13, \table, \down
    .if (\a == \b) || (\a == 13) || (\b == 13) || (\a == 15) || (\b == 15)
    brk     #1
    .else
    \insn   w\a, w\b, [x15], #8
    .endif
    SLOW_TAIL
.endm

// ---- Batches -------------------------------------------------------------------------------------------------

// The guest registers are in Context::regs while a batch runs, so w0-w14 are scratch. Element i occupies the 16
// bytes at x19 + 8 + 16 * i; batch.h defines the fields.
.macro ELEMENT_REGISTERS i
    ldp     w0, w1, [x19, #(8 + 16 * (\i))]
    ldp     w2, w3, [x19, #(16 + 16 * (\i))]
    ubfx    x4, x0, #8, #5
    ubfx    x5, x0, #13, #5
    ldr     w4, [x25, x4, lsl #2]       // m
    ldr     w5, [x25, x5, lsl #2]       // n
.endm

.macro ELEMENT_A i
    ELEMENT_REGISTERS \i
    ror     w4, w4, w0
    add     w6, w5, w3
    and     w4, w4, w1
    lsr     w8, w0, #26
    eor     w4, w4, w2
    ubfx    x9, x0, #18, #5
    and     w7, w5, w4
    add     w6, w6, w4
    lsl     x7, x7, x8
    sub     w6, w6, w7
    str     w6, [x25, x9, lsl #2]
.endm

// Leaves the address in w6 and the page bias in x7; w17 tells fa_batch_fault which slot failed.
.macro ELEMENT_TRANSLATE i, table
    ELEMENT_REGISTERS \i
    mov     w17, #(1 + 2 * (\i))
    lsl     w4, w4, w0
    add     w5, w5, w1
    add     w6, w5, w4
    ubfx    x9, x0, #18, #5
    lsr     w7, w6, #12
    and     w8, w6, w0, lsr #30
    ldr     x7, [\table, x7, lsl #3]
    cbnz    w8, fa_batch_fault
    cbz     x7, fa_batch_fault
.endm

.macro ELEMENT_L i
    ELEMENT_TRANSLATE \i, x22
    and     x8, x6, #0xfffffffc
    lsl     w6, w6, #3
    ldr     w8, [x7, x8]
    lsr     w8, w8, w6
    and     w8, w8, w2
    eor     w8, w8, w3
    sub     w8, w8, w3
    str     w8, [x25, x9, lsl #2]
.endm

// Last element. Leaves the flags in NZCV, the branch decision in bit 0 of w26 and x19 before the count slot.
.macro ELEMENT_B i
    ELEMENT_REGISTERS \i
    ldp     w10, w11, [x19, #(24 + 16 * (\i))]   // taken per NZCV value, preserved flags
    ror     w4, w4, w0
    ubfx    x9, x0, #18, #5
    and     w4, w4, w1
    eor     w4, w4, w2
    add     w4, w4, w3
    mrs     x12, nzcv
    subs    w6, w5, w4
    mrs     x13, nzcv
    str     w6, [x25, x9, lsl #2]
    and     w12, w12, w11
    and     w14, w11, w13, lsr #26      // Z of the result for CBZ, zero for everything else
    bic     w13, w13, w11
    orr     w12, w12, w13
    msr     nzcv, x12
    orr     w12, w14, w12, lsr #28
    lsr     w26, w10, w12
    add     x19, x19, #(24 + 16 * (\i))
.endm

.macro ELEMENT_S i
    ELEMENT_TRANSLATE \i, x23
    ldr     w8, [x25, x9, lsl #2]
    tbz     w0, #23, 2f
    tbz     w0, #24, 1f
    strb    w8, [x7, x6]
    b       3f
1:  strh    w8, [x7, x6]
    b       3f
2:  str     w8, [x7, x6]
3:
.endm

.macro BATCH_ELEMENTS i, type, rest:vararg
    ELEMENT_\type \i
    .ifnb \rest
    BATCH_ELEMENTS "(\i + 1)", \rest
    .endif
.endm

// Opens a handler whose address goes to a table.
.macro TABLE_ENTRY padding=0
    .p2align 4
    .rept   \padding / 4
    nop
    .endr
77: CONST_SECTION
    .long   77b - fa_base
    .popsection
.endm

.macro BATCH_HANDLER count, types:vararg
    TABLE_ENTRY
    SPILL_GUEST
    BATCH_ELEMENTS 0, \types
    RELOAD_GUEST
    ldp     w16, w17, [x19, #(8 + 16 * (\count))]!
    add     x16, x20, x16
    br      x16
.endm

.macro BATCH_BRANCH_HANDLER count, types:vararg
    TABLE_ENTRY
    SPILL_GUEST
    BATCH_ELEMENTS 0, \types
    ELEMENT_B (\count)
    RELOAD_GUEST
    tbnz    w26, #0, 1f
    NEXT_AFTER_SLOT
1:  TAKE_BRANCH
.endm

// The shape `types` followed by every longer shape that starts with it.
.macro BATCH_TREE count, types:vararg
    BATCH_HANDLER (\count), \types
    .if (\count) < FA_BATCH_MAX
    BATCH_TREE "(\count + 1)", \types, A
    BATCH_TREE "(\count + 1)", \types, L
    BATCH_TREE "(\count + 1)", \types, S
    BATCH_BRANCH_HANDLER (\count), \types
    .endif
.endm

// LDM / STM. Slots: {base register | (base after the transfer) << 8, offset}, {4 bits per register}, writeback amount
// in the third. Loading pc leaves it in T.
.macro BLOCK_HANDLER load, count
    TABLE_ENTRY
    SPILL_GUEST
    ldp     w0, w1, [x19, #8]           // registers, offset of the lowest address
    ldr     x2, [x19, #16]              // register list
    ldr     w3, [x19, #24]              // writeback amount
    ubfx    x4, x0, #0, #5
    ubfx    x5, x0, #8, #5
    ldr     w4, [x25, x4, lsl #2]
    mov     w17, #1
    add     w6, w4, w1
    add     w3, w4, w3
    add     w8, w6, #(4 * \count - 4)
    lsr     w7, w6, #12
    eor     w8, w8, w6
    and     w9, w6, #3
    .if \load
    ldr     x7, [x22, x7, lsl #3]
    .else
    ldr     x7, [x23, x7, lsl #3]
    .endif
    orr     w9, w9, w8, lsr #12
    cbz     x7, fa_batch_fault
    cbnz    w9, fa_batch_fault
    add     x7, x7, x6
    .if \load
    str     w3, [x25, x5, lsl #2]
    .endif
    .set    i, 0
    .rept   \count
    ubfx    x8, x2, #(4 * i), #4
    .if \load
    ldr     w9, [x7, #(4 * i)]
    str     w9, [x25, x8, lsl #2]
    .else
    ldr     w9, [x25, x8, lsl #2]
    str     w9, [x7, #(4 * i)]
    .endif
    .set    i, i + 1
    .endr
    .if \load
    ldr     w15, [x25, #60]
    .else
    str     w3, [x25, x5, lsl #2]
    .endif
    RELOAD_GUEST
    ldp     w16, w17, [x19, #32]!
    add     x16, x20, x16
    br      x16
.endm

// Reached only through the tables.
.macro TABLE_BODY
    brk     #1
.endm

.macro SLOW_BODY
    b       fa_slow
.endm

.macro HELPER_BODY
    b       fa_helper
.endm

.macro MULXY_BODY a, b, u0, u1, u2, u3
    lsl     w16, w\a, w17
    lsr     w17, w17, #8
    asr     w16, w16, #16
    lsl     w17, w\b, w17
    asr     w17, w17, #16
    mul     w15, w16, w17
    NEXT
.endm

.macro ADDQ_BODY a, b, u0, u1, u2, u3
    sxtw    x16, w\b
    add     x16, x16, w15, sxtw
    sxtw    x17, w16
    mov     w\a, w16
    eor     x17, x17, x16
    cbnz    x17, 1f
    NEXT
1:  ldr     w17, [x25, #FA_CTX_NZCV]
    orr     w17, w17, #0x08000000
    str     w17, [x25, #FA_CTX_NZCV]
    NEXT
.endm

.macro MULWY_BODY a, b, u0, u1, u2, u3
    lsl     w17, w\b, w17
    asr     w17, w17, #16
    smull   x15, w\a, w17
    ubfx    x15, x15, #16, #32
    NEXT
.endm

.macro SAT_BODY a, b, signed, u0, u1, u2
    asr     w16, w\b, w17
    lsr     w17, w17, #8
    mov     w26, #-1
    lsl     w26, w26, w17               // bits that the result cannot have
    .if \signed
    eor     w15, w16, w16, asr #31
    and     w15, w15, w26
    eon     w17, w26, w16, asr #31
    .else
    and     w15, w16, w26
    mvn     w17, w26
    bic     w17, w17, w16, asr #31
    .endif
    neg     w26, w15
    orr     w15, w15, w26               // bit 31: out of range
    eor     w17, w17, w16
    and     w17, w17, w15, asr #31
    ldr     w26, [x25, #FA_CTX_NZCV]
    lsr     w15, w15, #31
    eor     w\a, w16, w17
    orr     w26, w26, w15, lsl #27
    str     w26, [x25, #FA_CTX_NZCV]
    NEXT
.endm

.macro LSLSI_BODY a, b, u0, u1, u2, u3
    mrs     x16, nzcv
    lsl     x26, x\b, x17
    mov     w\a, w26
    tst     w26, w26
    and     w16, w16, #0x10000000
    mrs     x17, nzcv
    lsr     x26, x26, #32
    orr     w16, w16, w17
    bfi     w16, w26, #29, #1
    msr     nzcv, x16
    NEXT
.endm

.macro RIGHTSI_BODY a, b, insn, u0, u1, u2
    mrs     x16, nzcv
    lsl     x26, x\b, #32
    \insn   x26, x26, x17               // result above, carry in bit 31
    lsr     x17, x26, #32
    mov     w\a, w17
    tst     w17, w17
    and     w16, w16, #0x10000000
    mrs     x17, nzcv
    lsr     w26, w26, #31
    orr     w16, w16, w17
    bfi     w16, w26, #29, #1
    msr     nzcv, x16
    NEXT
.endm

.macro HIGH_BODY a, u0, u1
    lsr     x\a, x15, #32
    NEXT
.endm

.macro LINK_BODY
    mov     w16, #FA_EXIT_LINK
    b       fa_leave
.endm

// ---- VFP -----------------------------------------------------------------------------------------------------
//
// `r` is s or d, `sh` the scale of its indices.

// Sets up the floating-point environment of the guest when the first instruction since the kernel was entered, or since
// the last SVC, needs it. Comes first in a handler, which starts again afterwards. Where an earlier op of the trace has
// done the check the translator lets ops enter the handler behind it. That is the entry that matters, so it is the one
// that is aligned. Encode adds the padding to the address of a handler, the tables of VFP groups contain it.
.macro VFP_ENVIRONMENT
    .rept   FA_VFP_PADDING / 4
    nop
    .endr
    cbz     w27, fa_vfp_start
.endm

// x16 = n, x26 = m, x17 = d
.macro VFP_FIELDS
    and     x16, x17, #0xff
    ubfx    x26, x17, #8, #8
    lsr     w17, w17, #24
.endm

.macro VFP_LOAD_NM r, sh
    VFP_FIELDS
    ldr     \r\()0, [x25, x16, lsl #\sh]
    ldr     \r\()1, [x25, x26, lsl #\sh]
.endm

.macro VFP_STORE_D r, sh
    str     \r\()0, [x25, x17, lsl #\sh]
.endm

.macro VFP_BRANCH_FAULT i, insn, reg
    .if (\i) == 0
    \insn   \reg, fa_vfp_fault0
    .elseif (\i) == 1
    \insn   \reg, fa_vfp_fault1
    .elseif (\i) == 2
    \insn   \reg, fa_vfp_fault2
    .elseif (\i) == 3
    \insn   \reg, fa_vfp_fault3
    .elseif (\i) == 4
    \insn   \reg, fa_vfp_fault4
    .else
    \insn   \reg, fa_vfp_fault5
    .endif
.endm

// w26 = address. Leaves the page bias in x16 and the register index in x17. A doubleword only needs the alignment of a
// word and must not cross a page.
.macro VFP_TRANSLATE i, r, table
    lsr     w16, w26, #12
    lsr     w17, w17, #24
    .ifc \r, d
    add     w30, w26, #4
    eor     w30, w30, w26
    bfi     w30, w26, #0, #2
    ldr     x16, [\table, x16, lsl #3]
    and     w30, w30, #0xfffff003
    .else
    ldr     x16, [\table, x16, lsl #3]
    and     w30, w26, #3
    .endif
    VFP_BRANCH_FAULT \i, cbz, x16
    VFP_BRANCH_FAULT \i, cbnz, w30
.endm

.macro VFP_ADDRESS
    ubfx    x16, x17, #16, #6
    ldr     w26, [x25, x16, lsl #2]
    add     w26, w26, w17, sxth
.endm

.macro VFP_ELEMENT_L i, r, sh
    VFP_ADDRESS
    VFP_TRANSLATE \i, \r, x22
    ldr     \r\()0, [x16, x26]
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ELEMENT_S i, r, sh
    VFP_ADDRESS
    VFP_TRANSLATE \i, \r, x23
    ldr     \r\()0, [x25, x17, lsl #\sh]
    str     \r\()0, [x16, x26]
.endm

.macro VFP_ELEMENT_SP i, r, sh
    VFP_ADDRESS
    VFP_TRANSLATE \i, \r, x23
    str     \r\()0, [x16, x26]
.endm

// n or m is the value in v0: only the other operand is left to load, into v1.
.macro VFP_LOAD_OTHER r, sh, other
    .ifc \other, m
    ubfx    x16, x17, #8, #8
    .else
    and     x16, x17, #0xff
    .endif
    lsr     w17, w17, #24
    ldr     \r\()1, [x25, x16, lsl #\sh]
.endm

.macro VFP_ARITHMETIC r, sh, insn
    VFP_LOAD_NM \r, \sh
    \insn   \r\()0, \r\()0, \r\()1
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ARITHMETIC_N r, sh, insn
    VFP_LOAD_OTHER \r, \sh, m
    \insn   \r\()0, \r\()0, \r\()1
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ARITHMETIC_M r, sh, insn
    VFP_LOAD_OTHER \r, \sh, n
    \insn   \r\()0, \r\()1, \r\()0
    VFP_STORE_D \r, \sh
.endm

// Rounded twice. Negating the product with FNMUL instead of subtracting it keeps the sign of NaNs right.
.macro VFP_ACCUMULATE r, sh, insn
    VFP_LOAD_NM \r, \sh
    ldr     \r\()2, [x25, x17, lsl #\sh]
    \insn   \r\()0, \r\()0, \r\()1
    fadd    \r\()0, \r\()2, \r\()0
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ACCUMULATE_N r, sh, insn
    VFP_LOAD_OTHER \r, \sh, m
    ldr     \r\()2, [x25, x17, lsl #\sh]
    \insn   \r\()0, \r\()0, \r\()1
    fadd    \r\()0, \r\()2, \r\()0
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ACCUMULATE_M r, sh, insn
    VFP_LOAD_OTHER \r, \sh, n
    ldr     \r\()2, [x25, x17, lsl #\sh]
    \insn   \r\()0, \r\()1, \r\()0
    fadd    \r\()0, \r\()2, \r\()0
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ACCUMULATE_D r, sh, insn
    VFP_FIELDS
    ldr     \r\()1, [x25, x16, lsl #\sh]
    ldr     \r\()2, [x25, x26, lsl #\sh]
    \insn   \r\()1, \r\()1, \r\()2
    fadd    \r\()0, \r\()0, \r\()1
    VFP_STORE_D \r, \sh
.endm

.macro VFP_ELEMENT_A i, r, sh
    VFP_ARITHMETIC \r, \sh, fadd
.endm
.macro VFP_ELEMENT_AN i, r, sh
    VFP_ARITHMETIC_N \r, \sh, fadd
.endm
.macro VFP_ELEMENT_AM i, r, sh
    VFP_ARITHMETIC_M \r, \sh, fadd
.endm
.macro VFP_ELEMENT_B i, r, sh
    VFP_ARITHMETIC \r, \sh, fsub
.endm
.macro VFP_ELEMENT_BN i, r, sh
    VFP_ARITHMETIC_N \r, \sh, fsub
.endm
.macro VFP_ELEMENT_BM i, r, sh
    VFP_ARITHMETIC_M \r, \sh, fsub
.endm
.macro VFP_ELEMENT_M i, r, sh
    VFP_ARITHMETIC \r, \sh, fmul
.endm
.macro VFP_ELEMENT_MN i, r, sh
    VFP_ARITHMETIC_N \r, \sh, fmul
.endm
.macro VFP_ELEMENT_MM i, r, sh
    VFP_ARITHMETIC_M \r, \sh, fmul
.endm
.macro VFP_ELEMENT_F i, r, sh
    VFP_ACCUMULATE \r, \sh, fmul
.endm
.macro VFP_ELEMENT_FN i, r, sh
    VFP_ACCUMULATE_N \r, \sh, fmul
.endm
.macro VFP_ELEMENT_FM i, r, sh
    VFP_ACCUMULATE_M \r, \sh, fmul
.endm
.macro VFP_ELEMENT_FD i, r, sh
    VFP_ACCUMULATE_D \r, \sh, fmul
.endm
.macro VFP_ELEMENT_X i, r, sh
    VFP_ACCUMULATE \r, \sh, fnmul
.endm
.macro VFP_ELEMENT_XN i, r, sh
    VFP_ACCUMULATE_N \r, \sh, fnmul
.endm
.macro VFP_ELEMENT_XM i, r, sh
    VFP_ACCUMULATE_M \r, \sh, fnmul
.endm
.macro VFP_ELEMENT_XD i, r, sh
    VFP_ACCUMULATE_D \r, \sh, fnmul
.endm

.macro VFP_ELEMENTS r, sh, i, type, rest:vararg
    .if (\i) > 0
    ldr     w17, [x19, #(8 * (\i) + 4)]
    .endif
    VFP_ELEMENT_\type \i, \r, \sh
    .ifnb \rest
    VFP_ELEMENTS \r, \sh, "(\i + 1)", \rest
    .endif
.endm

.macro VFP_HANDLER r, sh, count, types:vararg
    .set    calculates, 0
    .irp type, \types
    .ifnc \type, L
    .ifnc \type, S
    .ifnc \type, SP
    .set    calculates, 1
    .endif
    .endif
    .endif
    .endr
    .if calculates
    TABLE_ENTRY FA_VFP_PADDING
    cbz     w27, fa_vfp_start
    .else
    TABLE_ENTRY
    .endif
    VFP_ELEMENTS \r, \sh, 0, \types
    ldp     w16, w17, [x19, #(8 * (\count))]!
    add     x16, x20, x16
    br      x16
.endm

// The shape `types` followed by every longer shape that starts with it; VfpShapeIndex relies on the order.
.macro VFP_TREE depth, r, sh, count, types:vararg
    VFP_HANDLER \r, \sh, (\count), \types
    .if (\count) < \depth
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, L
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, S
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, A
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, B
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, M
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, F
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, X
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, SP
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, AN
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, AM
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, BN
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, BM
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, MN
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, MM
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, FN
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, FM
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, FD
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, XN
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, XM
    VFP_TREE \depth, \r, \sh, "(\count + 1)", \types, XD
    .endif
.endm

.macro VFP_LOAD_BODY a, r, sh
    str     w\a, [x25, #(4 * \a)]
    add     w26, w\a, w17, sxth
    VFP_TRANSLATE 0, \r, x22
    ldr     \r\()0, [x16, x26]
    VFP_STORE_D \r, \sh
    NEXT
.endm

.macro VFP_STORE_BODY a, r, sh
    str     w\a, [x25, #(4 * \a)]
    add     w26, w\a, w17, sxth
    VFP_TRANSLATE 0, \r, x23
    ldr     \r\()0, [x25, x17, lsl #\sh]
    str     \r\()0, [x16, x26]
    NEXT
.endm

.macro PUBLISH_BODY a, u0, u1
    str     w\a, [x25, #(4 * \a)]
    NEXT
.endm

.macro PUBLISH2_BODY a, b, u0, u1, u2, u3
    str     w\a, [x25, #(4 * \a)]
    str     w\b, [x25, #(4 * \b)]
    NEXT
.endm

.macro VLITERAL_BODY r, sh
    mov     w26, w17
    str     w17, [x25, #FA_CTX_LITERAL_BASE]
    ldr     w17, [x19, #12]
    VFP_TRANSLATE 1, \r, x22
    ldr     \r\()0, [x16, x26]
    VFP_STORE_D \r, \sh
    NEXT_AFTER_SLOT
.endm

.macro VFP_FAMILY name, body, args:vararg
    .p2align 4
fa_\name:
    \body   \args
    .p2align 4
fa_\name\()_end:
.endm

.macro VFP_BINARY r, sh, insn
    VFP_ENVIRONMENT
    VFP_LOAD_NM \r, \sh
    \insn   \r\()0, \r\()0, \r\()1
    VFP_STORE_D \r, \sh
    NEXT
.endm

.macro VFP_NEGATED_SUM r, sh, multiply
    VFP_ENVIRONMENT
    VFP_LOAD_NM \r, \sh
    ldr     \r\()2, [x25, x17, lsl #\sh]
    \multiply \r\()0, \r\()0, \r\()1
    fneg    \r\()2, \r\()2
    fadd    \r\()0, \r\()2, \r\()0
    VFP_STORE_D \r, \sh
    NEXT
.endm

// One operand, in m. `from` and `to` are the registers to load and store, with up to two instructions between.
.macro VFP_UNARY from, from_sh, to, to_sh, first, second
    ubfx    x26, x17, #8, #8
    lsr     w17, w17, #24
    ldr     \from, [x25, x26, lsl #\from_sh]
    \first
    \second
    str     \to, [x25, x17, lsl #\to_sh]
    NEXT
.endm

// The operand is in v0.
.macro VFP_UNARY_0 from, from_sh, to, to_sh, first, second
    lsr     w17, w17, #24
    \first
    \second
    str     \to, [x25, x17, lsl #\to_sh]
    NEXT
.endm

.macro VFP_CONVERT args:vararg
    VFP_ENVIRONMENT
    VFP_UNARY \args
.endm

.macro VFP_CONVERT_0 args:vararg
    VFP_ENVIRONMENT
    VFP_UNARY_0 \args
.endm

.macro VIMM_S_BODY
    and     x16, x17, #0xff
    and     w17, w17, #0xfff80000
    str     w17, [x25, x16, lsl #2]
    NEXT
.endm

.macro VIMM_D_BODY
    and     x16, x17, #0xff
    and     x17, x17, #0xffff0000
    lsl     x17, x17, #32
    str     x17, [x25, x16, lsl #3]
    NEXT
.endm

.macro VPUT_BODY a, u0, u1
    str     w\a, [x25, x17, lsl #2]
    NEXT
.endm

.macro VGET_BODY a, u0, u1
    ldr     w\a, [x25, x17, lsl #2]
    NEXT
.endm

.macro VPUT2_BODY a, b, u0, u1, u2, u3
    and     x16, x17, #0xff
    lsr     w17, w17, #8
    str     w\a, [x25, x16, lsl #2]
    str     w\b, [x25, x17, lsl #2]
    NEXT
.endm

.macro VGET2_BODY a, b, u0, u1, u2, u3
    and     x16, x17, #0xff
    lsr     w17, w17, #8
    ldr     w\a, [x25, x16, lsl #2]
    ldr     w\b, [x25, x17, lsl #2]
    NEXT
.endm

// x15 = host address. Values are read from the file in the size they were probably written in.
.macro VBLOCK_HANDLER count, load, r
    TABLE_ENTRY
    add     x16, x25, x17, lsl #2
    .set    at, 0
    .ifc \r, d
    .rept   \count / 4
    .if \load
    ldp     d0, d1, [x15, #at]
    stp     d0, d1, [x16, #at]
    .else
    ldp     d0, d1, [x16, #at]
    stp     d0, d1, [x15, #at]
    .endif
    .set    at, at + 16
    .endr
    .endif
    .rept   (\count - at / 4) / 2
    .if \load
    ldr     d0, [x15, #at]
    str     d0, [x16, #at]
    .else
    .ifc \r, d
    ldr     d0, [x16, #at]
    str     d0, [x15, #at]
    .else
    ldp     s0, s1, [x16, #at]
    stp     s0, s1, [x15, #at]
    .endif
    .endif
    .set    at, at + 8
    .endr
    .if \count & 1
    .if \load
    ldr     s0, [x15, #at]
    str     s0, [x16, #at]
    .else
    ldr     s0, [x16, #at]
    str     s0, [x15, #at]
    .endif
    .endif
    NEXT
.endm

.macro VFLAGS_BODY
    ldr     w16, [x25, #FA_CTX_FPSCR_NZCV]
    msr     nzcv, x16
    NEXT
.endm

.macro VMRS_BODY a, u0, u1
    mov     w16, #0
    cbz     x27, 1f
    mrs     x16, fpsr
1:  ldr     w17, fa_fpsr_mask
    ldr     w26, [x25, #FA_CTX_FPSCR]
    and     w16, w16, w17
    ldr     w17, [x25, #FA_CTX_FPSCR_NZCV]
    orr     w16, w16, w26
    orr     w\a, w16, w17
    NEXT
.endm

// Short vectors are for the reference interpreter.
.macro VMSR_BODY a, u0, u1
    and     w16, w\a, #(7 << 16)
    mov     w17, w\a
    cbnz    w16, 9f
    b       fa_vmsr
9:  b       fa_slow
.endm

// Compares the operands; `in_v0` is the one that is there: none, n or m.
.macro VCMP_OPERANDS r, sh, insn, in_v0=none
    .ifc \in_v0, n
    ubfx    x26, x17, #8, #8
    ldr     \r\()3, [x25, x26, lsl #\sh]
    \insn   \r\()0, \r\()3
    .else
    and     x16, x17, #0xff
    ldr     \r\()2, [x25, x16, lsl #\sh]
    .ifc \in_v0, m
    \insn   \r\()2, \r\()0
    .else
    ubfx    x26, x17, #8, #8
    ldr     \r\()3, [x25, x26, lsl #\sh]
    \insn   \r\()2, \r\()3
    .endif
    .endif
.endm

.macro VCMP_BODY r, sh, insn
    VFP_ENVIRONMENT
    mrs     x15, nzcv
    VCMP_OPERANDS \r, \sh, \insn
    mrs     x16, nzcv
    msr     nzcv, x15
    str     w16, [x25, #FA_CTX_FPSCR_NZCV]
    NEXT
.endm

.macro VCMPF_BODY r, sh, insn, in_v0
    VFP_ENVIRONMENT
    VCMP_OPERANDS \r, \sh, \insn, \in_v0
    mrs     x16, nzcv
    str     w16, [x25, #FA_CTX_FPSCR_NZCV]
    NEXT
.endm

.macro VCMPB_FAMILY name, r, sh, insn, in_v0, branch
    .p2align 4
fa_\name:
    .irp cc, eq,ne,cs,cc,mi,pl,vs,vc,hi,ls,ge,lt,gt,le,al,nv
    VFP_ENVIRONMENT
    VCMP_OPERANDS \r, \sh, \insn, \in_v0
    mrs     x16, nzcv
    str     w16, [x25, #FA_CTX_FPSCR_NZCV]
    \branch \cc
    .p2align 4
    .endr
fa_\name\()_end:
.endm

// ---- Entry, exits, slow path ---------------------------------------------------------------------------------

.macro RELOAD_GUEST
    ldp     w0, w1, [x25, #0]
    ldp     w2, w3, [x25, #8]
    ldp     w4, w5, [x25, #16]
    ldp     w6, w7, [x25, #24]
    ldp     w8, w9, [x25, #32]
    ldp     w10, w11, [x25, #40]
    ldp     w12, w13, [x25, #48]
    ldr     w14, [x25, #56]
.endm

.macro SPILL_GUEST
    stp     w0, w1, [x25, #0]
    stp     w2, w3, [x25, #8]
    stp     w4, w5, [x25, #16]
    stp     w6, w7, [x25, #24]
    stp     w8, w9, [x25, #32]
    stp     w10, w11, [x25, #40]
    stp     w12, w13, [x25, #48]
    stp     w14, wzr, [x25, #56]
.endm

.macro LOAD_GUEST
    ldr     w16, [x25, #FA_CTX_NZCV]
    and     w16, w16, #0xf0000000
    msr     nzcv, x16
    ldr     x21, [x25, #FA_CTX_BUDGET]
    ldr     x27, [x25, #FA_CTX_VFP_ACTIVE]
    RELOAD_GUEST
.endm

.macro STORE_STATUS
    mrs     x17, nzcv
    ldr     w26, [x25, #FA_CTX_NZCV]
    and     w26, w26, #0x0fffffff
    orr     w26, w26, w17
    str     w26, [x25, #FA_CTX_NZCV]
    str     x21, [x25, #FA_CTX_BUDGET]
    str     x19, [x25, #FA_CTX_IP]
.endm

.macro STORE_GUEST
    STORE_STATUS
    SPILL_GUEST
.endm

// The host's branch prediction depends on the low bits of the addresses of the handlers: an unlucky position made one
// loop 25% slower. With this alignment they do not change with the rest of the program, nor with the load address.
    .p2align 14
    .globl SYMBOL(fastarm_arm64_run)
SYMBOL(fastarm_arm64_run):
    stp     x29, x30, [sp, #-96]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    stp     x25, x26, [sp, #64]
    stp     x27, x28, [sp, #80]
    mov     x25, x0
    adr     x20, fa_base
    ldp     x22, x23, [x25, #FA_CTX_READ_TABLE]
    ldr     x24, [x25, #FA_CTX_JUMP_CACHE]
    ldr     x19, [x25, #FA_CTX_IP]      // always a trace header
    mov     x28, x19
    LOAD_GUEST
    ldr     w16, [x25, #FA_CTX_EXIT]    // is it in compact form?
    cbnz    w16, fa_enter_slow
    NEXT

    .p2align 4
fa_batch_fault:                             // w17 = slot of the failing element, the registers are in Context
    add     x19, x19, x17, lsl #3
    STORE_STATUS
    b       fa_slow_stored
fa_slow:
    STORE_GUEST
fa_slow_stored:
    mov     x0, x25
    mov     x1, x19
    bl      SYMBOL(fastarm_slow_exec)
    cbz     x0, 1f
    mov     x19, x0
    ldr     d0, [x25, #FA_CTX_VFP_RESULT]
    LOAD_GUEST
    NEXT
1:  ldr     x27, [x25, #FA_CTX_VFP_ACTIVE]
    mov     w16, #FA_EXIT_STOP
    b       fa_return

fa_helper:
    str     w17, [x25, #FA_CTX_TEMP]
    STORE_GUEST
    mov     x0, x25
    ldr     w1, [x25, #FA_CTX_TEMP]
    bl      SYMBOL(fastarm_helper_exec)
    tbz     w0, #0, 1f
    LOAD_GUEST
    NEXT
1:  LOAD_GUEST
    b       fa_slow

fa_exit_indirect:
    mov     w16, #FA_EXIT_INDIRECT
    str     x15, [x25, #FA_CTX_TEMP]
    b       fa_leave
// A trace is entered with the budget used up (x21 < 0) or in compact form (bit 0 of x19).
fa_enter_slow:
    and     x19, x19, #-2
    mov     x28, x19
    tbnz    x21, #63, fa_exit_budget
// The header slot holds {distance to the record slot, recent near visits | instructions << 16}.
    ldp     w17, w26, [x19]
    ldr     w16, [x19, w17, sxtw]
    ldp     w15, w30, [x25, #FA_CTX_EPOCH]
    sub     w16, w15, w16
    cbz     w16, 2f
    sub     w30, w30, w26, lsr #16
    str     w15, [x19, w17, sxtw]
    tbz     w30, #31, 1f
    add     w15, w15, #1
    mov     w30, #FA_EPOCH_INSTRUCTIONS
1:  stp     w15, w30, [x25, #FA_CTX_EPOCH]
    sub     w16, w16, #1
    cbz     w16, 2f
    ubfx    w17, w26, #1, #8            // a far visit
    bfi     w26, w17, #0, #16
    str     w26, [x19, #4]
    NEXT
2:  add     w26, w26, #1
    str     w26, [x19, #4]
    tbnz    w26, #FA_VISIT_BITS, 3f
    NEXT
3:  mov     w16, #FA_EXIT_PROMOTE
    b       fa_leave

fa_exit_budget:
    mov     w16, #FA_EXIT_BUDGET
fa_leave:
    STORE_GUEST
fa_return:
    str     w16, [x25, #FA_CTX_EXIT]
    cbnz    x27, fa_vfp_leave
fa_vfp_left:
    ldp     x19, x20, [sp, #16]
    ldp     x21, x22, [sp, #32]
    ldp     x23, x24, [sp, #48]
    ldp     x25, x26, [sp, #64]
    ldp     x27, x28, [sp, #80]
    ldp     x29, x30, [sp], #96
    ret

    .p2align 4
fa_vfp_leave:
    mrs     x16, fpsr
    str     xzr, [x25, #FA_CTX_VFP_ACTIVE]
    mov     w17, #0x9f
    movk    w17, #0x0800, lsl #16
    ldr     w26, [x25, #FA_CTX_FPSCR]
    and     w17, w17, w16
    orr     w26, w26, w17
    ldr     x17, [x25, #FA_CTX_HOST_FPSR]
    str     w26, [x25, #FA_CTX_FPSCR]
    eor     x16, x16, x17
    cbz     x16, 1f
    msr     fpsr, x17
1:  mrs     x16, fpcr
    ldr     x17, [x25, #FA_CTX_HOST_FPCR]
    eor     x16, x16, x17
    cbz     x16, fa_vfp_left
    msr     fpcr, x17
    b       fa_vfp_left

fa_vmsr:                                    // w17 = new FPSCR
    mov     w26, #0x009f
    and     w16, w17, #0xf0000000
    movk    w26, #0x0ff7, lsl #16
    str     w16, [x25, #FA_CTX_FPSCR_NZCV]
    and     w26, w26, w17
    str     w26, [x25, #FA_CTX_FPSCR]
    and     w26, w26, #0x07c00000
    cbz     x27, 1f
    mov     w27, #1
    str     x27, [x25, #FA_CTX_VFP_ACTIVE]
    mrs     x16, fpcr
    msr     fpsr, xzr
    eor     x16, x16, x26
    cbz     x16, 1f
    msr     fpcr, x26
1:  NEXT

    .p2align 4
fa_guard_failed:                            // target in x15
    ldr     x17, [x19, #8]
    tbnz    x17, #32, 1f
fa_indirect:
    INDIRECT
1:  sub     x21, x21, w17, uxtw
    mov     w16, #FA_EXIT_GUARD
    str     x15, [x25, #FA_CTX_TEMP]
    b       fa_leave

// ---- Handlers ------------------------------------------------------------------------------------------------

    .p2align 6
fa_base:
    FAMILY0 SLOW, SLOW_BODY
    FAMILY0 HELPER, HELPER_BODY
    FAMILY0 LINK, LINK_BODY
    FAMILY0 BATCH, TABLE_BODY
    FAMILY0 BLOCK, TABLE_BODY
    FAMILY0 JUMP, TAKE_BRANCH
    FAMILY0 SETCI, SETCI_BODY
    FAMILY_CC BCC, BCC_BODY
    FAMILY1 CBZ, CBZ_BODY, cbz
    FAMILY1 CBNZ, CBZ_BODY, cbnz
    FAMILY_CC SKIP, SKIP_BODY
    FAMILY1 BXR, BXR_BODY
    FAMILY1 GUARD, GUARD_BODY
    FAMILY1 MOVI, MOVI_BODY
    FAMILY1 NZ, NZ_BODY
    FAMILY1 NZ0, NZ0_BODY
    FAMILY1 TSTI, TSTI_BODY
    FAMILY1 TSTI0, TSTI0_BODY
    FAMILY1 SETC, SETC_BODY
    FAMILY1 HIGH, HIGH_BODY
    FAMILY1 GROUP_R, GROUP_BODY, x22
    FAMILY1 GROUP_W, GROUP_BODY, x23
    FAMILY1 LDR1, ONE, ldr
    FAMILY1 STR1, ONE, str

    .globl SYMBOL(fastarm_arm64_blocks)
    CONST_SECTION
    .p2align 2
SYMBOL(fastarm_arm64_blocks):
    .popsection
    .irp    n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16
    BLOCK_HANDLER 1, \n
    .endr
    .irp    n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16
    BLOCK_HANDLER 0, \n
    .endr
    .globl SYMBOL(fastarm_arm64_batches)
    CONST_SECTION
    .p2align 2
SYMBOL(fastarm_arm64_batches):
    .long   0                           // the empty shape
    .popsection
    BATCH_TREE 1, A
    BATCH_TREE 1, L
    BATCH_TREE 1, S

    FAMILY2 ADDI, ALUI, add
    FAMILY2 RSBI, ALUI_REVERSED, sub
    FAMILY2 ANDI, ALUI, and
    FAMILY2 ORRI, ALUI, orr
    FAMILY2 EORI, ALUI, eor
    FAMILY2 ADDSI, ALUI, adds
    FAMILY2 SUBSI, ALUI, subs
    FAMILY2 RSBSI, ALUI_REVERSED, subs
    FAMILY2 MOV, UNARY, mov
    FAMILY2 MVN, UNARY, mvn
    FAMILY2 LSLI, ALUI, lsl
    FAMILY2 LSRI, ALUI, lsr
    FAMILY2 ASRI, ALUI, asr
    FAMILY2 RORI, ALUI, ror
    FAMILY2 RRX, RRX_BODY
    FAMILY2 LSLR, SHIFT_ZERO, lsl
    FAMILY2 LSRR, SHIFT_ZERO, lsr
    FAMILY2 ASRR, SHIFT_SIGN
    FAMILY2 RORR, SHIFT_ROTATE
    FAMILY2 ADC, CARRY, adc
    FAMILY2 SBC, CARRY, sbc
    FAMILY2 RSC, CARRY_REVERSED, sbc
    FAMILY2 ADCS, CARRY, adcs
    FAMILY2 SBCS, CARRY, sbcs
    FAMILY2 RSCS, CARRY_REVERSED, sbcs
    FAMILY2 ADDSH, SHIFTED_ADD, add
    FAMILY2 SUBSH, SHIFTED_ADD, sub
    FAMILY2 UMULL, MULL, umull
    FAMILY2 SMULL, MULL, smull
    FAMILY2 SPLIT, SPLIT_BODY
    FAMILY2 ACCSPLIT, ACCSPLIT_BODY
    FAMILY2 UXTB, UNARY, uxtb
    FAMILY2 UXTH, UNARY, uxth
    FAMILY2 SXTB, UNARY, sxtb
    FAMILY2 SXTH, UNARY, sxth
    FAMILY2 CLZ, UNARY, clz
    FAMILY2 REV, UNARY, rev
    FAMILY2 REV16, UNARY, rev16
    FAMILY2 REVSH, REVSH_BODY
    FAMILY2 RBIT, UNARY, rbit
    FAMILY2 MULXY, MULXY_BODY
    FAMILY2 MULWY, MULWY_BODY
    FAMILY2 SSAT, SAT_BODY, 1
    FAMILY2 USAT, SAT_BODY, 0
    FAMILY2 ADDQ, ADDQ_BODY
    FAMILY2 UBFX, FIELD, lsr
    FAMILY2 SBFX, FIELD, asr

    FAMILY2 LDR_I, MEM_I, ldr, x22, 3
    FAMILY2 LDRB_I, MEM_I, ldrb, x22, 0
    FAMILY2 LDRH_I, MEM_I, ldrh, x22, 1
    FAMILY2 LDRSB_I, MEM_I, ldrsb, x22, 0
    FAMILY2 LDRSH_I, MEM_I, ldrsh, x22, 1
    FAMILY2 STR_I, MEM_I, str, x23, 3
    FAMILY2 STRB_I, MEM_I, strb, x23, 0
    FAMILY2 STRH_I, MEM_I, strh, x23, 1
    FAMILY2 LDR_POST, MEM_POST, ldr, x22, 3
    FAMILY2 LDRB_POST, MEM_POST, ldrb, x22, 0
    FAMILY2 STR_POST, MEM_POST, str, x23, 3
    FAMILY2 STRB_POST, MEM_POST, strb, x23, 0
    FAMILY2 LDR_PRE, MEM_PRE, ldr, x22, 3
    FAMILY2 LDRB_PRE, MEM_PRE, ldrb, x22, 0
    FAMILY2 STR_PRE, MEM_PRE, str, x23, 3
    FAMILY2 STRB_PRE, MEM_PRE, strb, x23, 0
    FAMILY2 LDP, PAIR, ldp
    FAMILY2 STP, PAIR, stp

    .p2align 4
fa_CSELI:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp cc, eq,ne,cs,cc,mi,pl,vs,vc,hi,ls,ge,lt,gt,le,al,nv
    csel    w\a, w17, w\a, \cc
    NEXT
    .p2align 4
    .endr
    .endr
fa_CSELI_end:

    .p2align 4
fa_MOVCC:
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .irp cc, eq,ne,cs,cc,mi,pl,vs,vc,hi,ls,ge,lt,gt,le,al,nv
    .irp c, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    csel    w\a, w\c, w\a, \cc
    NEXT
    .p2align 4
    .endr
    .endr
    .endr
fa_MOVCC_end:

    FAMILY0 LDR1_BXR, LDR1_BXR_BODY
    FAMILY0 LDR1_GUARD, LDR1_GUARD_BODY
    FAMILY2 LSLSI, LSLSI_BODY
    FAMILY2 LSRSI, RIGHTSI_BODY, lsr
    FAMILY2 ASRSI, RIGHTSI_BODY, asr
    FAMILY1 MOVT, MOVT_BODY
    FAMILY1 LDR_A, LDR_A_BODY
    FAMILY1 TBB, TABLE_BRANCH_BODY, ldrb, 0
    FAMILY1 TBH, TABLE_BRANCH_BODY, ldrh, 1
    FAMILY2 JUMP_TABLE, JUMP_TABLE_BODY
    FAMILY2 PUSH2, SP_PAIR_BODY, x23, stp, 1
    FAMILY2 POP2, SP_PAIR_BODY, x22, ldp, 0
    FAMILY1 GROUP_LDMIA, GROUP_WRITEBACK_BODY, x22, 0
    FAMILY1 GROUP_STMIA, GROUP_WRITEBACK_BODY, x23, 0
    FAMILY1 GROUP_STMDB, GROUP_WRITEBACK_BODY, x23, 1
    FAMILY_ACC CMPI_BCC, CMPI_BCC_BODY, BCC_BODY
    FAMILY_ACC SUBSI_BCC, SUBSI_BCC_BODY, BCC_BODY
    FAMILY_ACC TSTI_BCC, TSTI_BCC_BODY, TAKE_BRANCH
    FAMILY_ACC CMPI_BCC_LOOP, CMPI_BCC_BODY, LOOP_BODY
    FAMILY_ACC SUBSI_BCC_LOOP, SUBSI_BCC_BODY, LOOP_BODY
    FAMILY_ACC TSTI_BCC_LOOP, TSTI_BCC_BODY, TAKE_LOOP
    CMP_BCC_FAMILY CMP_BCC, BCC_BODY
    CMP_BCC_FAMILY CMP_BCC_LOOP, LOOP_BODY
    FAMILY_CC BCC_LOOP, LOOP_BODY
    FAMILY0 JUMP_LOOP, TAKE_LOOP

    FAMILY3 ADD, ALU3, add
    FAMILY3 SUB, ALU3, sub
    FAMILY3 AND, ALU3, and
    FAMILY3 ORR, ALU3, orr
    FAMILY3 EOR, ALU3, eor
    FAMILY3 BIC, ALU3, bic
    FAMILY3 ADDS, ALU3, adds
    FAMILY3 SUBS, ALU3, subs
    FAMILY3 MUL, ALU3, mul
    FAMILY3 ADD_LSL, ALU3_SHIFTED, add, lsl
    FAMILY3 ORR_LSL, ALU3_SHIFTED, orr, lsl
    FAMILY3 ORR_LSR, ALU3_SHIFTED, orr, lsr
    FAMILY3 EOR_LSR, ALU3_SHIFTED, eor, lsr
    FAMILY3 MLA_ACC, MLA_BODY
    FAMILY3 LDR_R, MEM_R, ldr, READ_WORD
    FAMILY3 LDRB_R, MEM_R, ldrb, READ_BYTE
    FAMILY3 STR_R, MEM_R, str, WRITE_WORD
    FAMILY3 LDRH_R, MEM_R, ldrh, READ_HALF

    FAMILY0 VGROUP_S, TABLE_BODY
    FAMILY0 VGROUP_D, TABLE_BODY
    FAMILY0 VBLOCK_LD, TABLE_BODY
    FAMILY0 VBLOCK_ST, TABLE_BODY
    FAMILY0 VBLOCK_STD, TABLE_BODY
    FAMILY1 VLD_S, VFP_LOAD_BODY, s, 2
    FAMILY1 VLD_D, VFP_LOAD_BODY, d, 3
    FAMILY1 VST_S, VFP_STORE_BODY, s, 2
    FAMILY1 VST_D, VFP_STORE_BODY, d, 3
    FAMILY1 PUBLISH, PUBLISH_BODY
    FAMILY2 PUBLISH2, PUBLISH2_BODY
    VFP_FAMILY VLITERAL_S, VLITERAL_BODY, s, 2
    VFP_FAMILY VLITERAL_D, VLITERAL_BODY, d, 3
    VFP_FAMILY VNMUL_S, VFP_BINARY, s, 2, fnmul
    VFP_FAMILY VNMUL_D, VFP_BINARY, d, 3, fnmul
    VFP_FAMILY VNMLA_S, VFP_NEGATED_SUM, s, 2, fnmul
    VFP_FAMILY VNMLA_D, VFP_NEGATED_SUM, d, 3, fnmul
    VFP_FAMILY VNMLS_S, VFP_NEGATED_SUM, s, 2, fmul
    VFP_FAMILY VNMLS_D, VFP_NEGATED_SUM, d, 3, fmul
    VFP_FAMILY VDIV_S, VFP_BINARY, s, 2, fdiv
    VFP_FAMILY VDIV_D, VFP_BINARY, d, 3, fdiv
    VFP_FAMILY VSQRT_S, VFP_CONVERT, s0, 2, s0, 2, "fsqrt s0, s0"
    VFP_FAMILY VSQRT_S_0, VFP_CONVERT_0, s0, 2, s0, 2, "fsqrt s0, s0"
    VFP_FAMILY VSQRT_D, VFP_CONVERT, d0, 3, d0, 3, "fsqrt d0, d0"
    VFP_FAMILY VSQRT_D_0, VFP_CONVERT_0, d0, 3, d0, 3, "fsqrt d0, d0"
    VFP_FAMILY VMOV_S, VFP_UNARY, s0, 2, s0, 2
    VFP_FAMILY VMOV_S_0, VFP_UNARY_0, s0, 2, s0, 2
    VFP_FAMILY VMOV_D, VFP_UNARY, d0, 3, d0, 3
    VFP_FAMILY VMOV_D_0, VFP_UNARY_0, d0, 3, d0, 3
    VFP_FAMILY VABS_S, VFP_UNARY, s0, 2, s0, 2, "fabs s0, s0"
    VFP_FAMILY VABS_S_0, VFP_UNARY_0, s0, 2, s0, 2, "fabs s0, s0"
    VFP_FAMILY VABS_D, VFP_UNARY, d0, 3, d0, 3, "fabs d0, d0"
    VFP_FAMILY VABS_D_0, VFP_UNARY_0, d0, 3, d0, 3, "fabs d0, d0"
    VFP_FAMILY VNEG_S, VFP_UNARY, s0, 2, s0, 2, "fneg s0, s0"
    VFP_FAMILY VNEG_S_0, VFP_UNARY_0, s0, 2, s0, 2, "fneg s0, s0"
    VFP_FAMILY VNEG_D, VFP_UNARY, d0, 3, d0, 3, "fneg d0, d0"
    VFP_FAMILY VNEG_D_0, VFP_UNARY_0, d0, 3, d0, 3, "fneg d0, d0"
    FAMILY0 VIMM_S, VIMM_S_BODY
    FAMILY0 VIMM_D, VIMM_D_BODY
    VFP_FAMILY VCVT_DS, VFP_CONVERT, s0, 2, d0, 3, "fcvt d0, s0"
    VFP_FAMILY VCVT_DS_0, VFP_CONVERT_0, s0, 2, d0, 3, "fcvt d0, s0"
    VFP_FAMILY VCVT_SD, VFP_CONVERT, d0, 3, s0, 2, "fcvt s0, d0"
    VFP_FAMILY VCVT_SD_0, VFP_CONVERT_0, d0, 3, s0, 2, "fcvt s0, d0"
    VFP_FAMILY VCVT_S_S32, VFP_CONVERT, s0, 2, s0, 2, "scvtf s0, s0"
    VFP_FAMILY VCVT_S_U32, VFP_CONVERT, s0, 2, s0, 2, "ucvtf s0, s0"
    VFP_FAMILY VCVT_D_S32, VFP_CONVERT, s0, 2, d0, 3, "sshll v0.2d, v0.2s, #0", "scvtf d0, d0"
    VFP_FAMILY VCVT_D_U32, VFP_CONVERT, s0, 2, d0, 3, "ucvtf d0, d0"
    VFP_FAMILY VCVT_S32_S, VFP_CONVERT, s0, 2, s0, 2, "fcvtzs s0, s0"
    VFP_FAMILY VCVT_S32_S_0, VFP_CONVERT_0, s0, 2, s0, 2, "fcvtzs s0, s0"
    VFP_FAMILY VCVT_U32_S, VFP_CONVERT, s0, 2, s0, 2, "fcvtzu s0, s0"
    VFP_FAMILY VCVT_U32_S_0, VFP_CONVERT_0, s0, 2, s0, 2, "fcvtzu s0, s0"
    VFP_FAMILY VCVT_S32_D, VFP_CONVERT, d0, 3, w16, 2, "fcvtzs w16, d0"
    VFP_FAMILY VCVT_S32_D_0, VFP_CONVERT_0, d0, 3, w16, 2, "fcvtzs w16, d0"
    VFP_FAMILY VCVT_U32_D, VFP_CONVERT, d0, 3, w16, 2, "fcvtzu w16, d0"
    VFP_FAMILY VCVT_U32_D_0, VFP_CONVERT_0, d0, 3, w16, 2, "fcvtzu w16, d0"
    FAMILY1 VPUT, VPUT_BODY
    FAMILY1 VGET, VGET_BODY
    FAMILY2 VPUT2, VPUT2_BODY
    FAMILY2 VGET2, VGET2_BODY
    FAMILY0 VFLAGS, VFLAGS_BODY
    FAMILY1 VMRS, VMRS_BODY
    FAMILY1 VMSR, VMSR_BODY
    VFP_FAMILY VCMP_S, VCMP_BODY, s, 2, fcmp
    VFP_FAMILY VCMPE_S, VCMP_BODY, s, 2, fcmpe
    VFP_FAMILY VCMP_D, VCMP_BODY, d, 3, fcmp
    VFP_FAMILY VCMPE_D, VCMP_BODY, d, 3, fcmpe
    VFP_FAMILY VCMPF_S, VCMPF_BODY, s, 2, fcmp, none
    VFP_FAMILY VCMPFE_S, VCMPF_BODY, s, 2, fcmpe, none
    VFP_FAMILY VCMPF_D, VCMPF_BODY, d, 3, fcmp, none
    VFP_FAMILY VCMPFE_D, VCMPF_BODY, d, 3, fcmpe, none
    VFP_FAMILY VCMPF_S_N, VCMPF_BODY, s, 2, fcmp, n
    VFP_FAMILY VCMPFE_S_N, VCMPF_BODY, s, 2, fcmpe, n
    VFP_FAMILY VCMPF_D_N, VCMPF_BODY, d, 3, fcmp, n
    VFP_FAMILY VCMPFE_D_N, VCMPF_BODY, d, 3, fcmpe, n
    VFP_FAMILY VCMPF_S_M, VCMPF_BODY, s, 2, fcmp, m
    VFP_FAMILY VCMPFE_S_M, VCMPF_BODY, s, 2, fcmpe, m
    VFP_FAMILY VCMPF_D_M, VCMPF_BODY, d, 3, fcmp, m
    VFP_FAMILY VCMPFE_D_M, VCMPF_BODY, d, 3, fcmpe, m
    VCMPB_FAMILY VCMPB_S, s, 2, fcmp, none, BCC_BODY
    VCMPB_FAMILY VCMPBE_S, s, 2, fcmpe, none, BCC_BODY
    VCMPB_FAMILY VCMPB_D, d, 3, fcmp, none, BCC_BODY
    VCMPB_FAMILY VCMPBE_D, d, 3, fcmpe, none, BCC_BODY
    VCMPB_FAMILY VCMPB_S_N, s, 2, fcmp, n, BCC_BODY
    VCMPB_FAMILY VCMPBE_S_N, s, 2, fcmpe, n, BCC_BODY
    VCMPB_FAMILY VCMPB_D_N, d, 3, fcmp, n, BCC_BODY
    VCMPB_FAMILY VCMPBE_D_N, d, 3, fcmpe, n, BCC_BODY
    VCMPB_FAMILY VCMPB_S_M, s, 2, fcmp, m, BCC_BODY
    VCMPB_FAMILY VCMPBE_S_M, s, 2, fcmpe, m, BCC_BODY
    VCMPB_FAMILY VCMPB_D_M, d, 3, fcmp, m, BCC_BODY
    VCMPB_FAMILY VCMPBE_D_M, d, 3, fcmpe, m, BCC_BODY
    VCMPB_FAMILY VCMPB_S_LOOP, s, 2, fcmp, none, LOOP_BODY
    VCMPB_FAMILY VCMPBE_S_LOOP, s, 2, fcmpe, none, LOOP_BODY
    VCMPB_FAMILY VCMPB_D_LOOP, d, 3, fcmp, none, LOOP_BODY
    VCMPB_FAMILY VCMPBE_D_LOOP, d, 3, fcmpe, none, LOOP_BODY
    VCMPB_FAMILY VCMPB_S_N_LOOP, s, 2, fcmp, n, LOOP_BODY
    VCMPB_FAMILY VCMPBE_S_N_LOOP, s, 2, fcmpe, n, LOOP_BODY
    VCMPB_FAMILY VCMPB_D_N_LOOP, d, 3, fcmp, n, LOOP_BODY
    VCMPB_FAMILY VCMPBE_D_N_LOOP, d, 3, fcmpe, n, LOOP_BODY
    VCMPB_FAMILY VCMPB_S_M_LOOP, s, 2, fcmp, m, LOOP_BODY
    VCMPB_FAMILY VCMPBE_S_M_LOOP, s, 2, fcmpe, m, LOOP_BODY
    VCMPB_FAMILY VCMPB_D_M_LOOP, d, 3, fcmp, m, LOOP_BODY
    VCMPB_FAMILY VCMPBE_D_M_LOOP, d, 3, fcmpe, m, LOOP_BODY

    .globl SYMBOL(fastarm_arm64_vfp_blocks)
    CONST_SECTION
    .p2align 2
SYMBOL(fastarm_arm64_vfp_blocks):
    .popsection
.macro VBLOCK_HANDLERS load, r
    .irp    n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
    VBLOCK_HANDLER \n, \load, \r
    .endr
.endm
    VBLOCK_HANDLERS 1, d
    VBLOCK_HANDLERS 0, s
    VBLOCK_HANDLERS 0, d

.macro VFP_SHAPES name, depth, r, sh
    .globl SYMBOL(\name)
    CONST_SECTION
    .p2align 2
SYMBOL(\name):
    .long   0                           // the empty shape
    .popsection
    .irp type, L,S,A,B,M,F,X,SP,AN,AM,BN,BM,MN,MM,FN,FM,FD,XN,XM,XD
    VFP_TREE \depth, \r, \sh, 1, \type
    .endr
.endm
    VFP_SHAPES fastarm_arm64_vfp_d, FA_VFP_DEPTH_D, d, 3
    .p2align 4
fa_vfp_fault5:
    add     x19, x19, #8
fa_vfp_fault4:
    add     x19, x19, #8
fa_vfp_fault3:
    add     x19, x19, #8
fa_vfp_fault2:
    add     x19, x19, #8
fa_vfp_fault1:
    add     x19, x19, #8
fa_vfp_fault0:
    b       fa_slow

// See VFP_ENVIRONMENT; v0 may hold the result of the last op. The modes of the guest are the same bits as those of the
// host. Reading FPSR is slow and writing either register slower, so they are only written if that makes a difference.
fa_vfp_start:
    cbnz    x27, fa_scalar_mode
    mrs     x16, fpcr
    ldr     w17, [x25, #FA_CTX_FPSCR]
    mov     w27, #1
    str     x16, [x25, #FA_CTX_HOST_FPCR]
    str     x27, [x25, #FA_CTX_VFP_ACTIVE]
    and     w26, w17, #0x07c00000
    eor     x16, x16, x26
    cbz     x16, 1f
    msr     fpcr, x26
1:  mrs     x16, fpsr
    str     x16, [x25, #FA_CTX_HOST_FPSR]
    bic     w16, w16, w17               // flags the guest does not have
    cbz     w16, 2f
    msr     fpsr, xzr
2:  ldp     w16, w17, [x19]
    add     x16, x20, x16
    br      x16
    VFP_SHAPES fastarm_arm64_vfp_s, FA_VFP_DEPTH_S, s, 2

#include "kernel_neon.inc"

#if defined(__ELF__)
    .section .note.GNU-stack, "", %progbits
#endif
