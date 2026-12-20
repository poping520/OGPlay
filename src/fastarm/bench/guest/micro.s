@ Micro benchmarks: r0 = iterations, r1 = data base, result in r0. bench.cpp holds a C++ twin of each one.
@ Assembled for A32, and with THUMB defined for Thumb, where the same source has IT instructions as well.
    .syntax unified
    .text
#ifdef THUMB
    .thumb
#define FUNCTION(name) .thumb_func; name
#else
    .arm
#define FUNCTION(name) name
#endif

@ 10 instructions per iteration, no memory.
    .globl micro_int_loop
FUNCTION(micro_int_loop):
    mov     r2, #1
    movw    r3, #0x1234
    movt    r3, #0x5678
    mov     r12, #0
1:  add     r2, r2, r3
    eor     r3, r3, r2
    sub     r12, r12, r2
    add     r3, r3, r0
    orr     r1, r2, #0x10
    and     r1, r1, r3
    add     r12, r12, r1, lsl #3
    mov     r3, r3, ror #7
    subs    r0, r0, #1
    bne     1b
    add     r0, r12, r3
    bx      lr

@ Data-dependent branches driven by an LFSR (unpredictable) mixed with counter branches (predictable).
    .globl micro_branch
FUNCTION(micro_branch):
    push    {r4, r5, r6, lr}
    movw    r2, #0xACE1
    movw    r3, #0xB400
    mov     r4, #0
    mov     r5, #0
1:  lsrs    r2, r2, #1
    it      cs
    eorcs   r2, r2, r3
    tst     r0, #3
    beq     2f
    cmp     r4, r5
    bhi     3f
    add     r4, r4, #3
    b       4f
2:  add     r5, r5, #7
    tst     r2, #4
    bne     4f
    add     r4, r4, #1
    b       4f
3:  sub     r4, r4, r2, lsr #12
    add     r5, r5, #1
4:  subs    r0, r0, #1
    bne     1b
    add     r0, r4, r5, lsl #8
    add     r0, r0, r2
    pop     {r4, r5, r6, pc}

@ Copies 16 KiB word by word, then sums it with indexed loads.
    .globl micro_mem_seq
FUNCTION(micro_mem_seq):
    push    {r4, r5, r6, r7, lr}
    mov     r6, #0
    mov     r4, #0
    mov     r5, r1
1:  str     r4, [r5], #4
    add     r4, r4, #17
    cmp     r4, #69632          @ 4096 * 17
    bne     1b
2:  mov     r4, r1
    add     r5, r1, #0x4000
    mov     r3, #4096
3:  ldr     r2, [r4], #4
    add     r2, r2, r0
    str     r2, [r5], #4
    subs    r3, r3, #1
    bne     3b
    add     r5, r1, #0x4000
    mov     r3, #0
4:  ldr     r2, [r5, r3, lsl #2]
    add     r3, r3, #1
    add     r6, r6, r2
    cmp     r3, #4096
    blt     4b
    subs    r0, r0, #1
    bne     2b
    mov     r0, r6
    pop     {r4, r5, r6, r7, pc}

@ Read-modify-write at LCG-selected words of a 1 MiB table.
    .globl micro_mem_rand
FUNCTION(micro_mem_rand):
    push    {r4, r5, r6, r7, lr}
    movw    r3, #0x660D
    movt    r3, #0x0019
    movw    r4, #0xF35F
    movt    r4, #0x3C6E
    mov     r2, #1
    mov     r7, #0
    mov     r5, #0
    mov     r6, #0x40000
1:  str     r5, [r1, r5, lsl #2]
    add     r5, r5, #1
    cmp     r5, r6
    bne     1b
2:  mla     r2, r2, r3, r4
    lsr     r5, r2, #14
    ldr     r6, [r1, r5, lsl #2]
    eor     r7, r7, r6
    add     r6, r6, r7
    str     r6, [r1, r5, lsl #2]
#ifdef THUMB
    lsr     r5, r2, #12
    ldrb    r5, [r1, r5]
#else
    ldrb    r5, [r1, r2, lsr #12]
#endif
    add     r7, r7, r5
    subs    r0, r0, #1
    bne     2b
    mov     r0, r7
    pop     {r4, r5, r6, r7, pc}

@ Leaf calls, framed calls and an indirect call per iteration.
    .globl micro_call
FUNCTION(micro_call):
    push    {r4, r5, r6, r7, lr}
    mov     r4, r0
    mov     r0, #0
    adr     r5, leaf_add
    adr     r6, leaf_xor
#ifdef THUMB
    adds    r5, r5, #1
    adds    r6, r6, #1
#endif
1:  mov     r1, r4
    bl      leaf_add
    bl      framed
    tst     r4, #1
    ite     eq
    moveq   r7, r5
    movne   r7, r6
    blx     r7
    subs    r4, r4, #1
    bne     1b
    pop     {r4, r5, r6, r7, pc}
FUNCTION(leaf_add):
    add     r0, r0, r1
    bx      lr
FUNCTION(leaf_xor):
    eor     r0, r0, r1, lsl #2
    bx      lr
FUNCTION(framed):
    push    {r4, r5, r6, lr}
    add     r4, r0, #1
    mov     r5, r1
    bl      leaf_xor
    add     r0, r0, r4
    sub     r0, r0, r5
    pop     {r4, r5, r6, pc}
