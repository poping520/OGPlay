@ More micro benchmarks in the manner of micro.s, in a file of their own to leave the other programs in place.
    .syntax unified
    .text
#ifdef THUMB
    .thumb
#define FUNCTION(name) .thumb_func; name
#else
    .arm
#define FUNCTION(name) name
#endif

@ What compilers make of min, max, clamp, abs and saturating counters: short conditional sequences, no branches.
    .globl micro_it
FUNCTION(micro_it):
    push    {r4, r5, r6, r7, lr}
    movw    r2, #0x1234
    mov     r3, #0
    mov     r4, #0
    mov     r5, #100
1:  add     r2, r2, r2, lsl #3
    add     r2, r2, r0
    sbfx    r6, r2, #8, #12
    cmp     r6, #0
    it      mi
    rsbmi   r6, r6, #0
    cmp     r6, #255
    it      gt
    movgt   r6, #255
    cmp     r6, r5
    ite     lt
    addlt   r3, r3, r6
    subge   r3, r3, r5
    tst     r2, #64
    itt     ne
    ldrne   r7, [r1, r6, lsl #2]
    addne   r4, r4, r7
    cmp     r3, #4096
    itt     hi
    strhi   r3, [r1, r6, lsl #2]
    movhi   r3, #0
    subs    r0, r0, #1
    bne     1b
    add     r0, r3, r4
    pop     {r4, r5, r6, r7, pc}

@ A loop that calls small functions of the other instruction set, as games do with a library built differently.
    .balign 4
    .globl micro_interwork
FUNCTION(micro_interwork):
    push    {r4, r5, r6, lr}
    mov     r4, r0
    mov     r0, #0
    mov     r5, #7
1:  mov     r1, r4
    blx     other_mix
    add     r5, r5, r0
    eor     r1, r5, r4
    blx     other_add
    subs    r4, r4, #1
    bne     1b
    pop     {r4, r5, r6, pc}
    .balign 4
#ifdef THUMB
    .arm
#else
    .thumb
    .thumb_func
#endif
other_mix:
    add     r0, r0, r1
    eor     r0, r0, r0, lsr #7
    add     r0, r0, #3
    bx      lr
    .balign 4
#ifndef THUMB
    .thumb_func
#endif
other_add:
    add     r0, r0, r1
    bx      lr
    .balign 4
