// x27: 0 host, bit 32 Advanced SIMD, otherwise scalar VFP and the lower half is a count, see COUNT_VISITS. Only the first
// transition saves the caller's environment. Switching guest modes keeps cumulative FPSR (including QC) live.
fa_fpsr_mask:
    .long 0x0800009f
fa_neon_start:
    mov     w16, #0x03000000
    mov     x27, #(1 << 32)
    str     x27, [x25, #FA_CTX_VFP_ACTIVE]
    msr     fpcr, x16
    ldp     w16, w17, [x19]
    add     x16, x20, x16
    br      x16

// Saturation only needs the guest's FPSR.
.macro SIMD_FLAGS
    cbz     x27, fa_vfp_start
.endm

// Advanced SIMD flushes denormal numbers and has a default NaN, scalar VFP does what FPSCR says. Where the two alternate,
// as in most vectorised code, writing FPCR each time costs more than all the rest. So as long as x27 allows it, an
// operation runs in the modes of scalar VFP if it can be seen from its operands that this makes no difference.
// SIMD_ENV is in front of the body and SIMD_VISIT behind it; the body starts again if the modes have to be switched.
.macro SIMD_ENV
    tbz     x27, #32, 97f
98:
.endm

// `loads` fetches the operands, `count` registers from v4 on.
.macro SIMD_VISIT count, loads:vararg
97: cbz     w27, 96f
    sub     w27, w27, #1
    cbz     w27, 95f
    add     x15, x25, #FA_CTX_VFP
    \loads
    SIMD_CHECK \count
    cbz     w16, 98b
95: b       fa_neon_start
96: b       fa_vfp_start
.endm

// w16 = 0 if each element of the first `count` registers from v4 on is zero or has a magnitude from 2^-51 to below
// 2^126. Then no result, not even the product in VMLA or its sum with the third operand, is tiny, no estimate is, and
// there is no NaN to pass on. Without the sign, 2^-51 is 76 << 24, and subtracting that makes zero the largest value but
// for those below 2^-51. Uses v3 to v7.
.macro SIMD_CHECK count
    add     v4.4s, v4.4s, v4.4s
    .if \count > 1
    add     v5.4s, v5.4s, v5.4s
    .endif
    .if \count > 2
    add     v6.4s, v6.4s, v6.4s
    .endif
    movi    v3.4s, #76, lsl #24
    .if \count > 1
    umax    v7.4s, v4.4s, v5.4s
    .else
    mov     v7.16b, v4.16b
    .endif
    .if \count > 2
    umax    v7.4s, v7.4s, v6.4s
    sub     v6.4s, v6.4s, v3.4s
    .endif
    sub     v4.4s, v4.4s, v3.4s
    .if \count > 1
    sub     v5.4s, v5.4s, v3.4s
    umax    v4.4s, v4.4s, v5.4s
    .endif
    .if \count > 2
    umax    v4.4s, v4.4s, v6.4s
    .endif
    movi    v3.4s, #180, lsl #24
    movi    v5.4s, #253, lsl #24
    cmhi    v4.4s, v4.4s, v3.4s
    cmhs    v7.4s, v7.4s, v5.4s
    orr     v4.16b, v4.16b, v7.16b
    umaxv   s4, v4.4s
    fmov    w16, s4
.endm

.macro TLS_BODY a, x, y
    ldr     w\a, [x25, #FA_CTX_THREAD_POINTER]
    NEXT
.endm
.macro CLREX_BODY
    str     wzr, [x25, #FA_CTX_SIZE]
    NEXT
.endm
.macro DMB_BODY
    dmb     ish
    NEXT
.endm
.macro DSB_BODY
    dsb     ish
    NEXT
.endm
.macro ISB_BODY
    isb
    NEXT
.endm

// Direct word path. Address, version and expected value are shared with the C++ byte,
// halfword and doubleword paths. STREX returns in T, followed by MOV to the status register.
.macro LDREX_BODY a, b, x, y, z, u
    add     w15, w\b, w17
    and     w16, w15, #3
    cbnz    w16, 9f
    lsr     w16, w15, #12
    ldr     x16, [x22, x16, lsl #3]
    ldr     x26, [x25, #FA_CTX_MONITOR]
    cbz     x16, 9f
    ubfx    w17, w15, #3, #FA_MONITOR_BITS
    add     x26, x26, x17, lsl #3
    ldar    x17, [x26]
    ldr     w\a, [x16, x15]
    str     x17, [x25, #FA_CTX_VERSION]
    str     x\a, [x25, #FA_CTX_EXPECTED]
    str     w15, [x25, #FA_CTX_ADDRESS]
    mov     w16, #4
    str     w16, [x25, #FA_CTX_SIZE]
    SLOW_TAIL
.endm

.macro STREX_BODY a, b, x, y, z, u
    add     w15, w\b, w17
    fmov    s4, w\a
    b       fa_store_exclusive
.endm

// Label 9 is for accesses that need the slow path.
.macro STORE_EXCLUSIVE
    and     w16, w15, #3
    cbnz    w16, 9f
    ldr     x16, [x25, #FA_CTX_ADDRESS]
    movk    x15, #4, lsl #32
    eor     x16, x16, x15
    cbnz    x16, 7f
    lsr     w16, w15, #12
    ldr     x17, [x23, x16, lsl #3]
    ldr     x16, [x22, x16, lsl #3]
    cbz     x17, 9f
    eor     x16, x16, x17
    cbnz    x16, 9f
    add     x17, x17, w15, uxtw
    ldr     x26, [x25, #FA_CTX_MONITOR]
    ubfx    w15, w15, #3, #FA_MONITOR_BITS
    add     x26, x26, x15, lsl #3
    ldr     x30, [x25, #FA_CTX_VERSION]
    tbnz    x30, #0, 7f
    add     x16, x30, #1
#if defined(__ARM_FEATURE_ATOMICS)
    mov     x15, x30
    casal   x15, x16, [x26]
    eor     x15, x15, x30
    cbnz    x15, 7f
#else
// Match strong CAS. An interrupt may clear the host monitor even in a single-threaded
// replay. Retry that case locally while the guest version and value still match.
2:  ldaxr   x15, [x26]
    eor     x15, x15, x30
    cbnz    x15, 3f
    stlxr   w15, x16, [x26]
    cbnz    w15, 2b
    b       4f
3:  clrex
    b       7f
4:
#endif
#if defined(__ARM_FEATURE_ATOMICS)
    ldr     w16, [x25, #FA_CTX_EXPECTED]
    fmov    w15, s4
    casal   w16, w15, [x17]
    ldr     w15, [x25, #FA_CTX_EXPECTED]
    eor     w15, w15, w16
#else
2:  ldr     w16, [x25, #FA_CTX_EXPECTED]
    ldaxr   w15, [x17]
    eor     w15, w15, w16
    cbnz    w15, 1f
    fmov    w16, s4
    stlxr   w15, w16, [x17]
    cbnz    w15, 2b
    b       4f
1:  clrex
4:
#endif
    add     x30, x30, #2
    stlr    x30, [x26]
    cbz     w15, 8f
7:  mov     w15, #1
8:  str     wzr, [x25, #FA_CTX_SIZE]
.endm
fa_store_exclusive:
    STORE_EXCLUSIVE
    SLOW_TAIL

    FAMILY0 NEON, TABLE_BODY
    FAMILY1 TLS, TLS_BODY
    FAMILY0 CLREX, CLREX_BODY
    FAMILY0 DMB, DMB_BODY
    FAMILY0 DSB, DSB_BODY
    FAMILY0 ISB, ISB_BODY
    FAMILY2 LDREX, LDREX_BODY
    FAMILY2 STREX, STREX_BODY

// Those of VECTOR_BODY.
.macro SIMD_OPERANDS r, mode, shape, lane
    ubfx    w26, w17, #8, #8
    and     w16, w17, #255
    .ifc \mode,unary
    ldr     \r\()4, [x15,x26]
    .else
    ldr     \r\()4, [x15,x16]
    .if \lane
    add     x26, x15, x26
    ld1r    {v5.\shape}, [x26]
    .else
    ldr     \r\()5, [x15,x26]
    .endif
    .endif
    .ifc \mode,mac
    lsr     w16, w17, #16
    ldr     \r\()6, [x15,x16]
    .endif
.endm
.macro SIMD_LAST_OPERANDS r
    and     w16, w17, #255
    mov     v4.16b, v0.16b
    ldr     \r\()5, [x15,x16]
.endm

// The payload contains byte offsets relative to the VFP file. A separate table is
// generated at assembly time, so the threaded kernel never decodes an instruction.
.macro VECTOR_BODY insn, mode, r, shape, fp=0, lane=0
    TABLE_ENTRY
    .if \fp
    SIMD_ENV
    .endif
    .ifc \mode,sat
    SIMD_FLAGS
    .endif
    add     x15, x25, #FA_CTX_VFP
    ubfx    w26, w17, #8, #8
    and     w16, w17, #255
    lsr     w17, w17, #16
    .ifc \mode,unary
    ldr     \r\()1, [x15,x26]
    \insn   v0.\shape, v1.\shape
    .else
    ldr     \r\()1, [x15,x16]
    .if \lane
    add     x26, x15, x26
    ld1r    {v2.\shape}, [x26]
    .else
    ldr     \r\()2, [x15,x26]
    .endif
    .ifc \mode,acc
    ldr     \r\()0, [x15,x17]
    .endif
    .ifc \mode,mac
    ldr     \r\()0, [x15,x17]
    fmul    v1.\shape, v1.\shape, v2.\shape
    \insn   v0.\shape, v0.\shape, v1.\shape
    .else
    \insn   v0.\shape, v1.\shape, v2.\shape
    .endif
    .endif
    str     \r\()0, [x15,x17]
    NEXT
    .if \fp
    .ifc \mode,unary
    SIMD_VISIT 1, SIMD_OPERANDS \r, \mode, \shape, \lane
    .else
    .ifc \mode,mac
    SIMD_VISIT 3, SIMD_OPERANDS \r, \mode, \shape, \lane
    .else
    SIMD_VISIT 2, SIMD_OPERANDS \r, \mode, \shape, \lane
    .endif
    .endif
    .endif
.endm
.macro BYTES insn, mode
    VECTOR_BODY \insn, \mode, d, 8b
    VECTOR_BODY \insn, \mode, q, 16b
.endm
.macro INTS insn, mode, wide
    BYTES \insn, \mode
    VECTOR_BODY \insn, \mode, d, 4h
    VECTOR_BODY \insn, \mode, q, 8h
    VECTOR_BODY \insn, \mode, d, 2s
    VECTOR_BODY \insn, \mode, q, 4s
    .if \wide
    VECTOR_BODY \insn, \mode, d, 2d
    VECTOR_BODY \insn, \mode, q, 2d
    .endif
.endm
.macro BOTH signed, unsigned, mode, wide
    INTS \signed, \mode, \wide
    INTS \unsigned, \mode, \wide
.endm
.macro FLOATS insn, mode, lane=0
    VECTOR_BODY \insn, \mode, d, 2s, 1, \lane
    VECTOR_BODY \insn, \mode, q, 4s, 1, \lane
.endm
.macro SIGNS insn                       // the same in all modes
    VECTOR_BODY \insn, unary, d, 2s
    VECTOR_BODY \insn, unary, q, 4s
.endm
.macro SHIFT_RANGE insn, r, dest, src, bits, narrow
    .set amount, 1
    .rept \bits
    TABLE_ENTRY
    .if \narrow
    SIMD_FLAGS
    .endif
    add     x15, x25, #FA_CTX_VFP
    and     w16, w17, #255
    lsr     w17, w17, #16
    ldr     \r\()1, [x15,x16]
    .if !\narrow
    ldr     \r\()0, [x15,x17]
    .endif
    \insn   v0.\dest, v1.\src, #amount
    .if \narrow
    str     d0, [x15,x17]
    .else
    str     \r\()0, [x15,x17]
    .endif
    NEXT
    .set amount, amount+1
    .endr
.endm
.macro RIGHT_ACC insn
    SHIFT_RANGE \insn, d, 8b, 8b, 8, 0
    SHIFT_RANGE \insn, d, 4h, 4h, 16, 0
    SHIFT_RANGE \insn, d, 2s, 2s, 32, 0
    SHIFT_RANGE \insn, q, 16b, 16b, 8, 0
    SHIFT_RANGE \insn, q, 8h, 8h, 16, 0
    SHIFT_RANGE \insn, q, 4s, 4s, 32, 0
.endm
.macro NARROW insn
    SHIFT_RANGE \insn, q, 8b, 8h, 8, 1
    SHIFT_RANGE \insn, q, 4h, 4s, 16, 1
    SHIFT_RANGE \insn, q, 2s, 2d, 32, 1
.endm
.macro CONSTANT ignored
    .irp reg, d0,q0
    TABLE_ENTRY
    and     w16, w17, #255
    lsr     w17, w17, #8
    lsl     w17, w17, #8
    dup     v0.4s, w17
    add     x16, x25, x16, lsl #3
    str     \reg, [x16]
    NEXT
    .endr
.endm

// VLD1/VST1 transfer one to four consecutive D registers. Check explicit alignment
// and the last byte before touching memory. The translator emits writeback separately.
.macro STRUCTURE load
    .irp count, 1,2,3,4
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    TABLE_ENTRY
    lsr     w16, w\a, #12
    .if \load
    ldr     x16, [x22,x16,lsl #3]
    .else
    ldr     x16, [x23,x16,lsl #3]
    .endif
    add     w26, w\a, #(8*\count-1)
    eor     w26, w26, w\a
    lsr     w26, w26, #12
    and     w15, w\a, w17, lsr #8
    orr     w26, w26, w15
    cbnz    w26, 9f
    cbz     x16, 9f
    and     x17, x17, #255
    add     x17, x25, x17, lsl #3
    add     x16, x16, x\a
    .if \load
    .if \count==1
    ldr     d0, [x16]
    str     d0, [x17]
    .elseif \count==2
    ldr     q0, [x16]
    str     q0, [x17]
    .elseif \count==3
    ldr     q0, [x16]
    ldr     d1, [x16,#16]
    str     q0, [x17]
    str     d1, [x17,#16]
    .else
    ldp     q0,q1,[x16]
    stp     q0,q1,[x17]
    .endif
    .else
    .if \count==1
    ldr     d0, [x17]
    str     d0, [x16]
    .elseif \count==2
    ldr     q0, [x17]
    str     q0, [x16]
    .elseif \count==3
    ldr     q0, [x17]
    ldr     d1, [x17,#16]
    str     q0, [x16]
    str     d1, [x16,#16]
    .else
    ldp     q0,q1,[x17]
    stp     q0,q1,[x16]
    .endif
    .endif
    SLOW_TAIL
    .endr
    .endr
.endm

// One lane of 32 bits. The payload is its offset in Context.
.macro WORD load
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    TABLE_ENTRY
    lsr     w16, w\a, #12
    and     w26, w\a, #3
    .if \load
    ldr     x16, [x22,x16,lsl #3]
    .else
    ldr     x16, [x23,x16,lsl #3]
    .endif
    cbnz    w26, 9f
    cbz     x16, 9f
    .if \load
    ldr     s0, [x16,x\a]
    str     s0, [x25,x17]
    .else
    ldr     s0, [x25,x17]
    str     s0, [x16,x\a]
    .endif
    SLOW_TAIL
    .endr
.endm

// Interleaved structures with unit register stride. x15 is the base, published by MOV.
// Whole structures use one host load/store, with both sides staged before writeback.
.macro INTERLEAVE load, count, shape, bytes, r
    TABLE_ENTRY
    lsr     w16, w15, #12
    .if \load
    ldr     x16, [x22,x16,lsl #3]
    .else
    ldr     x16, [x23,x16,lsl #3]
    .endif
    add     w26, w15, #(\bytes*\count-1)
    eor     w26, w26, w15
    lsr     w26, w26, #12
    and     w30, w15, w17, lsr #8
    orr     w26, w26, w30
    cbnz    w26, 9f
    cbz     x16, 9f
    and     x17, x17, #255
    add     x17, x25, x17, lsl #3
    add     x16, x16, x15
    .if \load
    .if \count==2
    ld2     {v0.\shape,v1.\shape}, [x16]
    stp     \r\()0,\r\()1,[x17]
    .elseif \count==3
    ld3     {v0.\shape,v1.\shape,v2.\shape}, [x16]
    stp     d0,d1,[x17]
    str     d2,[x17,#16]
    .else
    ld4     {v0.\shape,v1.\shape,v2.\shape,v3.\shape}, [x16]
    stp     d0,d1,[x17]
    stp     d2,d3,[x17,#16]
    .endif
    .else
    .if \count==2
    ldp     \r\()0,\r\()1,[x17]
    st2     {v0.\shape,v1.\shape}, [x16]
    .elseif \count==3
    ldp     d0,d1,[x17]
    ldr     d2,[x17,#16]
    st3     {v0.\shape,v1.\shape,v2.\shape}, [x16]
    .else
    ldp     d0,d1,[x17]
    ldp     d2,d3,[x17,#16]
    st4     {v0.\shape,v1.\shape,v2.\shape,v3.\shape}, [x16]
    .endif
    .endif
    SLOW_TAIL
.endm
.macro INTERLEAVED load
    .irp count,2,3,4
    INTERLEAVE \load,\count,8b,8,d
    INTERLEAVE \load,\count,4h,8,d
    INTERLEAVE \load,\count,2s,8,d
    .endr
    INTERLEAVE \load,2,16b,16,q
    INTERLEAVE \load,2,8h,16,q
    INTERLEAVE \load,2,4s,16,q
.endm
.macro SHUFFLE first, second, r, shape
    TABLE_ENTRY
    add     x15, x25, #FA_CTX_VFP
    ubfx    w26, w17, #8, #8
    lsr     w17, w17, #16
    ldr     \r\()1, [x15,x17]
    ldr     \r\()2, [x15,x26]
    \first  v0.\shape,v1.\shape,v2.\shape
    \second v3.\shape,v1.\shape,v2.\shape
    str     \r\()0, [x15,x17]
    str     \r\()3, [x15,x26]
    NEXT
.endm
.macro SHUFFLES first, second
    SHUFFLE \first, \second, d, 8b
    SHUFFLE \first, \second, q, 16b
    SHUFFLE \first, \second, d, 4h
    SHUFFLE \first, \second, q, 8h
    SHUFFLE \first, \second, d, 2s
    SHUFFLE \first, \second, q, 4s
.endm

// A lane at a byte offset.
.macro DUPLICATE_TO reg, shape
    TABLE_ENTRY
    add     x15, x25, #FA_CTX_VFP
    and     w16, w17, #255
    lsr     w17, w17, #16
    add     x16, x15, x16
    ld1r    {v0.\shape}, [x16]
    str     \reg, [x15,x17]
    NEXT
.endm
.macro DUPLICATE ignored
    DUPLICATE_TO d0, 8b
    DUPLICATE_TO q0, 16b
    DUPLICATE_TO d0, 4h
    DUPLICATE_TO q0, 8h
    DUPLICATE_TO d0, 2s
    DUPLICATE_TO q0, 4s
.endm
.macro DUPLICATE_CORE_TO reg, shape
    .irp a, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    TABLE_ENTRY
    dup     v0.\shape, w\a
    str     \reg, [x25,x17]
    NEXT
    .endr
.endm
.macro DUPLICATES_OF_CORE ignored
    DUPLICATE_CORE_TO d0, 8b
    DUPLICATE_CORE_TO q0, 16b
    DUPLICATE_CORE_TO d0, 4h
    DUPLICATE_CORE_TO q0, 8h
    DUPLICATE_CORE_TO d0, 2s
    DUPLICATE_CORE_TO q0, 4s
.endm

.macro COPY last
    .irp reg, d0,q0
    TABLE_ENTRY
    add     x15, x25, #FA_CTX_VFP
    .if !\last
    and     w16, w17, #255
    ldr     \reg, [x15,x16]
    .endif
    lsr     w17, w17, #16
    str     \reg, [x15,x17]
    NEXT
    .endr
.endm
.macro LAST_RESULT insn, shape, reg, fp
    TABLE_ENTRY
    .if \fp
    SIMD_ENV
    .endif
    add     x15, x25, #FA_CTX_VFP
    and     w16, w17, #255
    lsr     w17, w17, #16
    ldr     \reg\()1, [x15,x16]
    \insn   v0.\shape,v0.\shape,v1.\shape
    str     \reg\()0, [x15,x17]
    NEXT
    .if \fp
    SIMD_VISIT 2, SIMD_LAST_OPERANDS \reg
    .endif
.endm
.macro FORWARD insn, narrow, wide, fp
    LAST_RESULT \insn, \narrow, d, \fp
    LAST_RESULT \insn, \wide, q, \fp
.endm

    .globl SYMBOL(fastarm_arm64_neon)
    CONST_SECTION
    .p2align 2
SYMBOL(fastarm_arm64_neon):
    .popsection
#define VECTOR(name, count, kind, ...) kind __VA_ARGS__
#include "neon_ops.def"
#undef VECTOR
