// Handlers of compact traces. The guest's core registers stay in Context::regs, so w0-w14 are scratch here; T is
// regs[15], except for host pointers and 64-bit products, which are in x15. w8 is the result of the last op, for most
// ops. Everything else is as in kernel_arm64.S.
//
// A handler executes a sequence of ops, its shape. It is the concatenation of one body per op: operands are data, so
// nothing but the choice of the shape has to be predicted by the host. compact_shapes.def lists the sequences.
//
// Op word: {c, b, a: 4 bits each, handler / 16 from fa_base: 20 bits, imm: 32 bits}. A body gets it in x0 and its
// address in x19. Every op names a handler that starts with it, for the case that the one before it faults or that a
// SKIP goes there.

// Within a handler x19 stays at its first op, because a chain of updates would cost half a cycle for each. c_offset is
// the distance to the current op, c_step that from there to the next one, c_id the number of the op in this file.
    .set    c_offset, 0
    .set    c_step, 8
    .set    c_id, 0

// An op can have modifiers in front of it in a shape. FROM_A, FROM_B and FROM_C: the operand is the result of the last op
// in the handler that had one, which is still in w8. IF_xx: the condition, which is otherwise data.
.macro C_PLAIN
    .set    c_from_a, 0
    .set    c_from_b, 0
    .set    c_from_c, 0
    .set    c_condition, 14
.endm
.macro C_MODIFIER_FROM operand
    .set    c_from_\operand, 1
.endm
.macro C_MODIFIER_IF condition
    .set    c_condition, \condition
.endm
.macro C_DEFINE_MODIFIER name, kind, value
    .set    c_modifier_\name, 1
    .macro C_MODIFIER_\name
    C_MODIFIER_\kind \value
    .endm
.endm
    C_DEFINE_MODIFIER FROM_A, FROM, a
    C_DEFINE_MODIFIER FROM_B, FROM, b
    C_DEFINE_MODIFIER FROM_C, FROM, c
    C_DEFINE_MODIFIER IF_EQ, IF, 0
    C_DEFINE_MODIFIER IF_NE, IF, 1
    C_DEFINE_MODIFIER IF_CS, IF, 2
    C_DEFINE_MODIFIER IF_CC, IF, 3
    C_DEFINE_MODIFIER IF_MI, IF, 4
    C_DEFINE_MODIFIER IF_PL, IF, 5
    C_DEFINE_MODIFIER IF_VS, IF, 6
    C_DEFINE_MODIFIER IF_VC, IF, 7
    C_DEFINE_MODIFIER IF_HI, IF, 8
    C_DEFINE_MODIFIER IF_LS, IF, 9
    C_DEFINE_MODIFIER IF_GE, IF, 10
    C_DEFINE_MODIFIER IF_LT, IF, 11
    C_DEFINE_MODIFIER IF_GT, IF, 12
    C_DEFINE_MODIFIER IF_LE, IF, 13
    C_PLAIN

// An instruction that needs the condition as text, for the one in c_condition or its opposite.
.macro C_WITH_CONDITION opposite, insn, operands:vararg
    .set    c_number, 0
    .irp    cc, eq, ne, cs, cc, mi, pl, vs, vc, hi, ls, ge, lt, gt, le
    .if     c_number == (c_condition ^ \opposite)
    \insn   \cc, \operands
    .endif
    .set    c_number, c_number + 1
    .endr
.endm
.macro C_BRANCH_CC cc, tail
    C_TO_TAIL \tail, b.\cc
.endm
.macro C_SELECT_CC cc, to, yes, no
    csel    \to, \yes, \no, \cc
.endm

.macro C_FETCH
    .set    c_offset, c_offset + c_step
    .set    c_step, 8
    ldr     x0, [x19, #c_offset]
.endm

.macro C_DISPATCH
    ubfx    x16, x0, #12, #20
    add     x16, x20, x16, lsl #4
    br      x16
.endm

.macro C_NEXT
    ldr     x0, [x19, #(c_offset + c_step)]!
    C_DISPATCH
.endm

.macro C_READ_A reg
    .if     c_from_a
    .ifnc   \reg, w8
    mov     \reg, w8
    .endif
    .else
    ubfx    x16, x0, #8, #4
    ldr     \reg, [x25, x16, lsl #2]
    .endif
.endm
.macro C_READ_B reg
    .if     c_from_b
    .ifnc   \reg, w8
    mov     \reg, w8
    .endif
    .else
    ubfx    x16, x0, #4, #4
    ldr     \reg, [x25, x16, lsl #2]
    .endif
.endm
.macro C_READ_C reg
    .if     c_from_c
    mov     \reg, w8
    .else
    and     x16, x0, #15
    ldr     \reg, [x25, x16, lsl #2]
    .endif
.endm
.macro C_WRITE_A reg
    ubfx    x16, x0, #8, #4
    str     \reg, [x25, x16, lsl #2]
.endm
.macro C_WRITE_B reg
    ubfx    x16, x0, #4, #4
    str     \reg, [x25, x16, lsl #2]
.endm

.macro C_READ_T reg
    ldr     \reg, [x25, #60]
.endm
.macro C_WRITE_T reg
    str     \reg, [x25, #60]
.endm

// For ops that end the handler: x19 = address of the op.
.macro C_LEAVE_HANDLER
    .if     c_offset
    add     x19, x19, #c_offset
    .endif
    .set    c_ends, 1
.endm

// Jumps to a tail of the current op: fault, branch, guard or skip. C_TAILS has the code, at the end of the handler.
.macro C_TO_TAIL_OF id, tail, insn, operands:vararg
    .set    Lc_offset_\id, c_offset
    .set    Lc_has_\tail\()_\id, 1
    .ifb    \operands
    \insn   Lc_\tail\()_\id
    .else
    \insn   \operands, Lc_\tail\()_\id
    .endif
.endm
.macro C_TO_TAIL tail, insn, operands:vararg
    .altmacro
    C_TO_TAIL_OF %c_id, \tail, \insn, \operands
    .noaltmacro
.endm

.macro C_CHECK_PERMISSION bit
    C_TO_TAIL fault, tbz, w7, #\bit
.endm
.macro C_FAULT_IF_NOT_ZERO reg
    C_TO_TAIL fault, cbnz, \reg
.endm

// Bit 0 of \reg: does the condition whose set of NZCV values is at bit `shift` of \mask hold?
.macro C_CONDITION reg, mask, shift=0
    mrs     x17, nzcv
    .if \shift
    lsr     x17, x17, #28
    orr     w17, w17, #\shift
    .else
    lsr     x17, x17, #28
    .endif
    lsr     \reg, \mask, w17
.endm

// ---- Data processing -----------------------------------------------------------------------------------------

.macro C_ALU3 insn
    C_READ_B w4
    C_READ_C w5
    \insn   w8, w4, w5
    C_WRITE_A w8
.endm
.macro C_ALUI insn
    C_READ_B w4
    lsr     x5, x0, #32
    \insn   w8, w4, w5
    C_WRITE_A w8
.endm
.macro C_ALUI_REVERSED insn
    C_READ_B w4
    lsr     x5, x0, #32
    \insn   w8, w5, w4
    C_WRITE_A w8
.endm
.macro C_UNARY insn
    C_READ_B w4
    \insn   w8, w4
    C_WRITE_A w8
.endm
.macro C_ALU3_SHIFTED insn, shift
    C_READ_B w4
    C_READ_C w5
    lsr     x6, x0, #32
    \shift  w5, w5, w6
    \insn   w8, w4, w5
    C_WRITE_A w8
.endm
.macro C_CARRY insn
    C_READ_B w4
    C_READ_T w5
    \insn   w8, w4, w5
    C_WRITE_A w8
.endm
.macro C_CARRY_REVERSED insn
    C_READ_B w4
    C_READ_T w5
    \insn   w8, w5, w4
    C_WRITE_A w8
.endm
.macro C_SHIFT_ZERO insn
    C_READ_A w4
    C_READ_B w5
    and     x5, x5, #0xff
    mov     w7, #63
    \insn   x4, x4, x5
    sub     w7, w7, w5                  // negative if the host has reduced the amount
    bic     w8, w4, w7, asr #31
    C_WRITE_T w8
.endm
.macro C_SHIFTED_ADD insn
    C_READ_A w4
    C_READ_B w5
    lsr     x6, x0, #32
    lsl     w5, w5, w6
    \insn   w8, w4, w5
    C_WRITE_T w8
.endm
.macro C_MULL insn
    C_READ_A w4
    C_READ_B w5
    \insn   x15, w4, w5
.endm
.macro C_FIELD insn
    C_READ_B w4
    lsr     x5, x0, #32
    lsl     w4, w4, w5
    lsr     w5, w5, #8
    \insn   w8, w4, w5
    C_WRITE_A w8
.endm

.macro C_ADD
    C_ALU3  add
.endm
.macro C_SUB
    C_ALU3  sub
.endm
.macro C_AND
    C_ALU3  and
.endm
.macro C_ORR
    C_ALU3  orr
.endm
.macro C_EOR
    C_ALU3  eor
.endm
.macro C_BIC
    C_ALU3  bic
.endm
.macro C_ADDS
    C_ALU3  adds
.endm
.macro C_SUBS
    C_ALU3  subs
.endm
.macro C_MUL
    C_ALU3  mul
.endm
.macro C_ADDI
    C_READ_B w4
    add     x8, x4, x0, lsr #32
    C_WRITE_A w8
.endm
.macro C_RSBI
    C_ALUI_REVERSED sub
.endm
.macro C_ANDI
    C_READ_B w4
    and     x8, x4, x0, lsr #32
    C_WRITE_A w8
.endm
.macro C_ORRI
    C_READ_B w4
    orr     x8, x4, x0, lsr #32
    C_WRITE_A w8
.endm
.macro C_EORI
    C_READ_B w4
    eor     x8, x4, x0, lsr #32
    C_WRITE_A w8
.endm
.macro C_ADDSI
    C_ALUI  adds
.endm
.macro C_SUBSI
    C_ALUI  subs
.endm
.macro C_RSBSI
    C_ALUI_REVERSED subs
.endm
.macro C_MOV
    C_READ_B w8
    C_WRITE_A w8
.endm
.macro C_MVN
    C_UNARY mvn
.endm
.macro C_LSLI
    C_ALUI  lsl
.endm
.macro C_LSRI
    C_ALUI  lsr
.endm
.macro C_ASRI
    C_ALUI  asr
.endm
.macro C_RORI
    C_ALUI  ror
.endm
.macro C_RRX
    C_READ_B w4
    cset    w5, cs
    extr    w8, w5, w4, #1
    C_WRITE_A w8
.endm
.macro C_LSLR
    C_SHIFT_ZERO lsl
.endm
.macro C_LSRR
    C_SHIFT_ZERO lsr
.endm
.macro C_ASRR
    C_READ_A w4
    C_READ_B w5
    and     w5, w5, #0xff
    lsr     w6, w5, #5
    cbz     w6, 1f
    mov     w5, #31
1:  asr     w8, w4, w5
    C_WRITE_T w8
.endm
.macro C_RORR
    C_READ_A w4
    C_READ_B w5
    ror     w8, w4, w5
    C_WRITE_T w8
.endm
.macro C_ADC
    C_CARRY adc
.endm
.macro C_SBC
    C_CARRY sbc
.endm
.macro C_RSC
    C_CARRY_REVERSED sbc
.endm
.macro C_ADCS
    C_CARRY adcs
.endm
.macro C_SBCS
    C_CARRY sbcs
.endm
.macro C_RSCS
    C_CARRY_REVERSED sbcs
.endm
.macro C_ADDSH
    C_SHIFTED_ADD add
.endm
.macro C_SUBSH
    C_SHIFTED_ADD sub
.endm
.macro C_UMULL
    C_MULL  umull
.endm
.macro C_SMULL
    C_MULL  smull
.endm
.macro C_SPLIT
    lsr     x4, x15, #32
    C_WRITE_A w15
    C_WRITE_B w4
.endm
.macro C_ACCSPLIT
    C_READ_A w4
    C_READ_B w5
    add     x4, x4, x5, lsl #32
    add     x15, x15, x4
    lsr     x4, x15, #32
    C_WRITE_A w15
    C_WRITE_B w4
.endm
.macro C_HIGH
    lsr     x8, x15, #32
    C_WRITE_A w8
.endm
.macro C_UXTB
    C_UNARY uxtb
.endm
.macro C_UXTH
    C_UNARY uxth
.endm
.macro C_SXTB
    C_UNARY sxtb
.endm
.macro C_SXTH
    C_UNARY sxth
.endm
.macro C_CLZ
    C_UNARY clz
.endm
.macro C_REV
    C_UNARY rev
.endm
.macro C_REV16
    C_UNARY rev16
.endm
.macro C_RBIT
    C_UNARY rbit
.endm
.macro C_REVSH
    C_READ_B w4
    rev     w4, w4
    asr     w8, w4, #16
    C_WRITE_A w8
.endm
.macro C_MULXY
    C_READ_A w4
    C_READ_B w5
    lsr     x6, x0, #32
    lsl     w4, w4, w6
    lsr     w6, w6, #8
    asr     w4, w4, #16
    lsl     w5, w5, w6
    asr     w5, w5, #16
    mul     w8, w4, w5
    C_WRITE_T w8
.endm
.macro C_MULWY
    C_READ_A w4
    C_READ_B w5
    lsr     x6, x0, #32
    lsl     w5, w5, w6
    asr     w5, w5, #16
    smull   x4, w4, w5
    lsr     x8, x4, #16
    C_WRITE_T w8
.endm
.macro C_ADDQ
    C_READ_B w4
    C_READ_T w5
    sxtw    x4, w4
    add     x4, x4, w5, sxtw
    mov     w8, w4
    C_WRITE_A w8
    sxtw    x5, w4
    eor     x5, x5, x4
    cbz     x5, 1f
    ldr     w4, [x25, #FA_CTX_NZCV]
    orr     w4, w4, #0x08000000
    str     w4, [x25, #FA_CTX_NZCV]
1:
.endm
.macro C_UBFX
    C_FIELD lsr
.endm
.macro C_SBFX
    C_FIELD asr
.endm
// The op is data, see AluParameters: ((n & N) + (x & K) + carry) - ((n & N & x) << s), x = (m << s1 >> s2) ^ I
.macro C_ALU
    C_READ_C w5
    C_READ_B w4
    lsr     x6, x0, #40
    lsl     x5, x5, x6
    lsr     x6, x0, #48
    asr     x5, x5, x6
    sbfx    x6, x0, #38, #1
    eor     w5, w5, w6
    sbfx    x6, x0, #39, #1
    and     w4, w4, w6
    and     w7, w4, w5
    sbfx    x6, x0, #46, #1
    and     w5, w5, w6
    ubfx    x6, x0, #47, #1
    add     w4, w4, w5
    lsr     x8, x0, #58
    add     w4, w4, w6
    lsl     x7, x7, x8
    sub     w8, w4, w7
    C_WRITE_A w8
.endm
.macro C_ADD_LSL
    C_ALU3_SHIFTED add, lsl
.endm
.macro C_ORR_LSL
    C_ALU3_SHIFTED orr, lsl
.endm
.macro C_ORR_LSR
    C_ALU3_SHIFTED orr, lsr
.endm
.macro C_EOR_LSR
    C_ALU3_SHIFTED eor, lsr
.endm
.macro C_MLA_ACC
    C_READ_B w4
    C_READ_C w5
    C_READ_A w6
    madd    w8, w4, w5, w6
    C_WRITE_A w8
.endm
.macro C_MOVI
    lsr     x8, x0, #32
    C_WRITE_A w8
.endm
.macro C_MOVT
    C_READ_A w4
    lsr     x8, x0, #32
    bfi     w4, w8, #16, #16
    mov     w8, w4
    C_WRITE_A w8
.endm

.macro C_MERGE_NZ mask                  // N and Z of the host flags with C and V of x5
    mrs     x6, nzcv
    and     w5, w5, #\mask
    orr     w5, w5, w6
.endm
.macro C_NZ
    C_READ_A w4
    mrs     x5, nzcv
    tst     w4, w4
    C_MERGE_NZ 0x30000000
    msr     nzcv, x5
.endm
.macro C_NZ0
    C_READ_A w4
    tst     w4, w4
.endm
.macro C_TSTI
    C_READ_A w4
    lsr     x6, x0, #32
    mrs     x5, nzcv
    tst     w4, w6
    C_MERGE_NZ 0x30000000
    msr     nzcv, x5
.endm
.macro C_TSTI0
    C_READ_A w4
    lsr     x6, x0, #32
    tst     w4, w6
.endm
.macro C_SETC
    C_READ_A w4
    lsr     x6, x0, #32
    mrs     x5, nzcv
    lsr     w4, w4, w6
    bfi     w5, w4, #29, #1
    msr     nzcv, x5
.endm
.macro C_SETCI
    lsr     x4, x0, #32
    mrs     x5, nzcv
    bfi     w5, w4, #29, #1
    msr     nzcv, x5
.endm
.macro C_LSLSI
    C_READ_B w4
    lsr     x6, x0, #32
    mrs     x5, nzcv
    lsl     x8, x4, x6
    tst     w8, w8
    C_WRITE_A w8
    lsr     x4, x8, #32
    C_MERGE_NZ 0x10000000
    bfi     w5, w4, #29, #1
    msr     nzcv, x5
.endm
.macro C_RIGHTSI insn
    C_READ_B w4
    lsr     x6, x0, #32
    mrs     x5, nzcv
    lsl     x4, x4, #32
    \insn   x4, x4, x6
    lsr     x8, x4, #32
    lsr     w4, w4, #31
    tst     w8, w8
    C_WRITE_A w8
    C_MERGE_NZ 0x10000000
    bfi     w5, w4, #29, #1
    msr     nzcv, x5
.endm
.macro C_LSRSI
    C_RIGHTSI lsr
.endm
.macro C_ASRSI
    C_RIGHTSI asr
.endm

.macro C_SELECT                         // a = condition ? w4 : w5, w6 = the NZCV values that pass
    .if     c_condition != 14
    C_WITH_CONDITION 0, C_SELECT_CC, w8, w4, w5
    .else
    C_CONDITION w6, w6
    eor     w4, w4, w5
    sbfx    w6, w6, #0, #1
    and     w4, w4, w6
    eor     w8, w4, w5
    .endif
    C_WRITE_A w8
.endm
// The encoder puts the set of NZCV values into imm.
.macro C_MOVCC
    C_READ_C w4
    C_READ_A w5
    .if     c_condition == 14
    lsr     x6, x0, #32
    .endif
    C_SELECT
.endm
// Here imm is in use.
.macro C_CSELI
    .if     c_condition == 14
    ubfx    x16, x0, #4, #4
    add     x16, x25, x16, lsl #1
    ldrh    w6, [x16, #FA_CTX_CONDITIONS]
    .endif
    C_READ_A w5
    lsr     x4, x0, #32
    C_SELECT
.endm

// ---- Memory --------------------------------------------------------------------------------------------------

// Check the low 32 bits of x6. The upper half may be anything.
.macro C_TRANSLATE bit, align
    ubfx    x7, x6, #12, #20
    .if \align
    and     w16, w6, #\align
    .endif
    ldrb    w7, [x22, x7]
    .if \align
    C_FAULT_IF_NOT_ZERO w16
    .endif
    C_CHECK_PERMISSION \bit
.endm
.macro C_LOAD_AT insn, align
    C_TRANSLATE FA_READ_BIT, \align
    \insn   w8, [x23, w6, uxtw]
    C_WRITE_A w8
.endm
.macro C_STORE_AT insn, align
    C_TRANSLATE FA_WRITE_BIT, \align
    C_READ_A w4
    \insn   w4, [x23, w6, uxtw]
.endm
.macro C_ADDRESS_I
    C_READ_B w6
    add     x6, x6, x0, lsr #32
.endm
.macro C_ADDRESS_R
    C_READ_C w5
    C_READ_B w6
    lsr     x7, x0, #32
    ror     x5, x5, x7
    add     x6, x6, x5
.endm
.macro C_ADVANCE_B                      // after a post-indexed access to x6
    add     x6, x6, x0, lsr #32
    C_WRITE_B w6
.endm

.macro C_LDR_I
    C_ADDRESS_I
    C_LOAD_AT ldr, 3
.endm
.macro C_LDRB_I
    C_ADDRESS_I
    C_LOAD_AT ldrb, 0
.endm
.macro C_LDRH_I
    C_ADDRESS_I
    C_LOAD_AT ldrh, 1
.endm
.macro C_LDRSB_I
    C_ADDRESS_I
    C_LOAD_AT ldrsb, 0
.endm
.macro C_LDRSH_I
    C_ADDRESS_I
    C_LOAD_AT ldrsh, 1
.endm
.macro C_STR_I
    C_ADDRESS_I
    C_STORE_AT str, 3
.endm
.macro C_STRB_I
    C_ADDRESS_I
    C_STORE_AT strb, 0
.endm
.macro C_STRH_I
    C_ADDRESS_I
    C_STORE_AT strh, 1
.endm
.macro C_LDR_POST
    C_READ_B w6
    C_LOAD_AT ldr, 3
    C_ADVANCE_B
.endm
.macro C_LDRB_POST
    C_READ_B w6
    C_LOAD_AT ldrb, 0
    C_ADVANCE_B
.endm
.macro C_STR_POST
    C_READ_B w6
    C_STORE_AT str, 3
    C_ADVANCE_B
.endm
.macro C_STRB_POST
    C_READ_B w6
    C_STORE_AT strb, 0
    C_ADVANCE_B
.endm
.macro C_LDR_PRE
    C_ADDRESS_I
    C_LOAD_AT ldr, 3
    C_WRITE_B w6
.endm
.macro C_LDRB_PRE
    C_ADDRESS_I
    C_LOAD_AT ldrb, 0
    C_WRITE_B w6
.endm
.macro C_STR_PRE
    C_ADDRESS_I
    C_STORE_AT str, 3
    C_WRITE_B w6
.endm
.macro C_STRB_PRE
    C_ADDRESS_I
    C_STORE_AT strb, 0
    C_WRITE_B w6
.endm
.macro C_LDR_R
    C_ADDRESS_R
    C_LOAD_AT ldr, 3
.endm
.macro C_LDRB_R
    C_ADDRESS_R
    C_LOAD_AT ldrb, 0
.endm
.macro C_LDRH_R
    C_ADDRESS_R
    C_LOAD_AT ldrh, 1
.endm
.macro C_STR_R
    C_ADDRESS_R
    C_STORE_AT str, 3
.endm
.macro C_LDR_A
    lsr     x6, x0, #32
    C_LOAD_AT ldr, 3
.endm

// x6 = lowest address, w5 = size - 4: the same checks as GROUP_BODY. Leaves the host address in x15.
.macro C_GROUP_CHECK bit
    add     w4, w6, w5
    ubfx    x7, x6, #12, #20
    eor     w4, w4, w6
    and     w5, w6, #3
    ldrb    w7, [x22, x7]
    orr     w4, w5, w4, lsr #12
    C_CHECK_PERMISSION \bit
    C_FAULT_IF_NOT_ZERO w4
    add     x15, x23, w6, uxtw
.endm
.macro C_GROUP bit
    C_READ_A w6
    sbfx    x4, x0, #32, #16
    lsr     x5, x0, #48
    add     w6, w6, w4
    C_GROUP_CHECK \bit
.endm
.macro C_GROUP_R
    C_GROUP FA_READ_BIT
.endm
.macro C_GROUP_W
    C_GROUP FA_WRITE_BIT
.endm
.macro C_GROUP_WRITEBACK bit, down, a
    .ifnb \a
    ldr     w12, [x25, #(4 * \a)]
    .else
    C_READ_A w12
    .endif
    lsr     x11, x0, #32
    .if \down
    sub     w12, w12, w11
    mov     w6, w12
    .else
    mov     w6, w12
    add     w12, w12, w11
    .endif
    sub     w5, w11, #4
    C_GROUP_CHECK \bit
    .ifnb \a
    str     w12, [x25, #(4 * \a)]
    .else
    C_WRITE_A w12
    .endif
.endm
.macro C_GROUP_LDMIA
    C_GROUP_WRITEBACK FA_READ_BIT, 0
.endm
.macro C_GROUP_STMIA
    C_GROUP_WRITEBACK FA_WRITE_BIT, 0
.endm
.macro C_GROUP_STMDB
    C_GROUP_WRITEBACK FA_WRITE_BIT, 1
.endm
.macro C_LDP
    ldp     w4, w5, [x15], #8
    C_WRITE_A w4
    C_WRITE_B w5
.endm
.macro C_STP
    C_READ_A w4
    C_READ_B w5
    stp     w4, w5, [x15], #8
.endm
.macro C_LDR1
    ldr     w8, [x15], #4
    C_WRITE_A w8
.endm
.macro C_STR1
    C_READ_A w4
    str     w4, [x15], #4
.endm
.macro C_PUSH2
    C_GROUP_WRITEBACK FA_WRITE_BIT, 1, 13
    C_STP
.endm
.macro C_POP2
    C_GROUP_WRITEBACK FA_READ_BIT, 0, 13
    C_LDP
.endm

// ---- Control flow --------------------------------------------------------------------------------------------

// The count slot of conditional branches is
// {NZCV values that branch | retired instructions << 16, distance}.
.macro C_BRANCH_IF insn, operands:vararg
    C_TO_TAIL branch, \insn, \operands
    .set    c_step, 16
.endm
.macro C_BRANCH_ON_CONDITION
    .if     c_condition != 14
    C_WITH_CONDITION 0, C_BRANCH_CC, branch
    .set    c_step, 16
    .else
    ldr     w7, [x19, #(c_offset + 8)]
    C_CONDITION w7, w7
    C_BRANCH_IF tbnz, w7, #0
    .endif
.endm
.macro C_BCC
    C_BRANCH_ON_CONDITION
.endm
.macro C_CBZ
    C_READ_A w4
    C_BRANCH_IF cbz, w4
.endm
.macro C_CBNZ
    C_READ_A w4
    C_BRANCH_IF cbnz, w4
.endm
.macro C_CMP_BCC
    C_READ_A w4
    C_READ_B w5
    cmp     w4, w5
    C_BRANCH_ON_CONDITION
.endm
.macro C_CMPI_BCC
    C_READ_A w4
    lsr     x5, x0, #32
    cmp     w4, w5
    C_BRANCH_ON_CONDITION
.endm
.macro C_SUBSI_BCC
    C_READ_A w4
    lsr     x5, x0, #32
    subs    w8, w4, w5
    C_WRITE_A w8
    C_BRANCH_ON_CONDITION
.endm
.macro C_TSTI_BCC
    C_TSTI
    C_BRANCH_ON_CONDITION
.endm
.macro C_GUARD
    C_READ_A w4
    lsr     x5, x0, #32
    eor     w6, w4, w5
    mov     w15, w4
    C_TO_TAIL guard, cbnz, w6
    .set    c_step, 16
.endm
.macro C_LDR1_GUARD
    ldr     w15, [x15]
    lsr     x5, x0, #32
    eor     w6, w15, w5
    C_TO_TAIL guard, cbnz, w6
    .set    c_step, 16
.endm

// imm = distance | NZCV values that go on << 16.
.macro C_SKIP
    .if     c_condition != 14
    C_WITH_CONDITION 1, C_BRANCH_CC, skip
    .else
    lsr     x4, x0, #32
    C_CONDITION w5, w4, 16
    C_TO_TAIL skip, tbz, w5, #0
    .endif
.endm

// The following end a handler.
.macro C_JUMP
    C_LEAVE_HANDLER
    C_TAKE 0
.endm
.macro C_BXR
    C_READ_A w15
    lsr     x17, x0, #32
    C_LEAVE_HANDLER
    b       fa_c_indirect
.endm
.macro C_LDR1_BXR
    ldr     w15, [x15]
    lsr     x17, x0, #32
    C_LEAVE_HANDLER
    b       fa_c_indirect
.endm
.macro C_JUMP_TABLE
    C_READ_B w5
    C_READ_A w6
    ubfx    x7, x0, #32, #8
    ror     x5, x5, x7
    add     x6, x6, x5
    C_TRANSLATE FA_READ_BIT, 3
    ldr     w15, [x23, w6, uxtw]
    lsr     x17, x0, #40
    C_LEAVE_HANDLER
    b       fa_c_indirect
.endm
.macro C_TABLE_BRANCH insn, shift
    C_READ_A w4
    lsr     x5, x0, #32
    add     w6, w5, w4, lsl #\shift
    ubfx    x7, x6, #12, #20
    ldrb    w7, [x22, x7]
    C_CHECK_PERMISSION FA_READ_BIT
    \insn   w15, [x23, x6]
    ldr     w17, [x19, #(c_offset + 8)]
    add     w15, w5, w15, lsl #1
    orr     w15, w15, #1
    lsr     w17, w17, #16
    C_LEAVE_HANDLER
    b       fa_c_indirect
.endm
.macro C_TBB
    C_TABLE_BRANCH ldrb, 0
.endm
.macro C_TBH
    C_TABLE_BRANCH ldrh, 1
.endm
.macro C_SLOW
    C_LEAVE_HANDLER
    b       fa_c_slow
.endm
.macro C_HELPER
    C_LEAVE_HANDLER
    b       fa_c_helper
.endm
.macro C_LINK
    mov     w16, #FA_EXIT_LINK
    C_LEAVE_HANDLER
    b       fa_c_leave
.endm
// The ops up to RETURN have the format of specialised traces.
.macro C_CALL
    C_LEAVE_HANDLER
    RELOAD_GUEST
    NEXT
.endm

// ---- Shared memory, status -----------------------------------------------------------------------------------

.macro C_TLS
    ldr     w8, [x25, #FA_CTX_THREAD_POINTER]
    C_WRITE_A w8
.endm
.macro C_DMB
    dmb     ish
.endm
.macro C_LDREX
    C_ADDRESS_I
    mov     w15, w6
    C_TRANSLATE FA_READ_BIT, 3
    ldr     x9, [x25, #FA_CTX_MONITOR]
    ubfx    w8, w15, #3, #FA_MONITOR_BITS
    add     x9, x9, x8, lsl #3
    ldar    x8, [x9]
    bic     x7, x7, #3                  // as in LDREX_BODY
    add     x7, x23, x7
    ldr     w4, [x7, w6, uxtw]
    str     x8, [x25, #FA_CTX_VERSION]
    str     x4, [x25, #FA_CTX_EXPECTED]
    mov     w8, #4
    str     w15, [x25, #FA_CTX_ADDRESS]
    str     w8, [x25, #FA_CTX_SIZE]
    C_WRITE_A w4
.endm
.macro C_STREX
    C_ADDRESS_I
    C_READ_A w4
    mov     w15, w6
    fmov    s4, w4
    C_LEAVE_HANDLER
    b       fa_c_store_exclusive
.endm

// ---- VFP -----------------------------------------------------------------------------------------------------
//
// Payloads are those of the specialised handlers, whose macros expect them in x17.

.macro C_VFP_ADDRESS r                  // x6 = address, w17 = register index
    ubfx    x16, x17, #16, #6
    ldr     w6, [x25, x16, lsl #2]
    add     w6, w6, w17, sxth
    lsr     w17, w17, #24
.endm
.macro C_VFP_TRANSLATE r, bit
    .ifc \r, d
    lsr     w7, w6, #12
    add     w5, w6, #4
    ldrb    w7, [x22, x7]
    eor     w5, w5, w6
    bfi     w5, w6, #0, #2
    and     w5, w5, #0xfffff003
    C_FAULT_IF_NOT_ZERO w5
    C_CHECK_PERMISSION \bit
    .else
    C_TRANSLATE \bit, 3
    .endif
.endm
.macro C_VFP_LOAD r, sh
    lsr     x17, x0, #32
    C_VFP_ADDRESS \r
    C_VFP_TRANSLATE \r, FA_READ_BIT
    ldr     \r\()0, [x23, w6, uxtw]
    VFP_STORE_D \r, \sh
.endm
.macro C_VFP_LOAD_ABSOLUTE r, sh        // imm = address, a:b = register index
    lsr     x6, x0, #32
    ubfx    x17, x0, #4, #8
    C_VFP_TRANSLATE \r, FA_READ_BIT
    ldr     \r\()0, [x23, w6, uxtw]
    VFP_STORE_D \r, \sh
.endm
.macro C_VFP_STORE r, sh
    lsr     x17, x0, #32
    C_VFP_ADDRESS \r
    C_VFP_TRANSLATE \r, FA_WRITE_BIT
    ldr     \r\()0, [x25, x17, lsl #\sh]
    str     \r\()0, [x23, w6, uxtw]
.endm
.macro C_VFP_STORE_LAST r, sh
    lsr     x17, x0, #32
    C_VFP_ADDRESS \r
    C_VFP_TRANSLATE \r, FA_WRITE_BIT
    str     \r\()0, [x23, w6, uxtw]
.endm
.macro C_VFP op, args:vararg
    lsr     x17, x0, #32
    \op     \args
.endm

.macro C_VCMP r, sh, insn
    mrs     x14, nzcv
    VCMP_OPERANDS \r, \sh, \insn
    mrs     x16, nzcv
    msr     nzcv, x14
    str     w16, [x25, #FA_CTX_FPSCR_NZCV]
.endm
.macro C_VCMPF r, sh, insn, in_v0
    VCMP_OPERANDS \r, \sh, \insn, \in_v0
    mrs     x16, nzcv
    str     w16, [x25, #FA_CTX_FPSCR_NZCV]
.endm
.macro C_VCMPB r, sh, insn, in_v0
    C_VCMPF \r, \sh, \insn, \in_v0
    C_BRANCH_ON_CONDITION
.endm
.macro C_VMRS
    mov     w5, #0
    cbz     x27, 1f
    mrs     x5, fpsr
1:  ldr     w7, fa_fpsr_mask
    ldr     w6, [x25, #FA_CTX_FPSCR]
    and     w5, w5, w7
    ldr     w7, [x25, #FA_CTX_FPSCR_NZCV]
    orr     w5, w5, w6
    orr     w5, w5, w7
    C_WRITE_A w5
.endm
.macro C_VMSR                           // short vectors are for the reference interpreter
    C_READ_A w17
    C_LEAVE_HANDLER
    b       fa_c_vmsr
.endm
.macro C_VPUT
    C_READ_A w4
    lsr     x17, x0, #32
    str     w4, [x25, x17, lsl #2]
.endm
.macro C_VGET
    lsr     x17, x0, #32
    ldr     w8, [x25, x17, lsl #2]
    C_WRITE_A w8
.endm
.macro C_VPUT2
    C_READ_A w4
    C_READ_B w5
    ubfx    x6, x0, #32, #8
    ubfx    x7, x0, #40, #8
    str     w4, [x25, x6, lsl #2]
    str     w5, [x25, x7, lsl #2]
.endm
.macro C_VGET2
    ubfx    x6, x0, #32, #8
    ubfx    x7, x0, #40, #8
    ldr     w4, [x25, x6, lsl #2]
    ldr     w5, [x25, x7, lsl #2]
    C_WRITE_A w4
    C_WRITE_B w5
.endm
// a:b = words - 1, imm = first one; x15 = host address
.macro C_VBLOCK load
    lsr     x17, x0, #32
    ubfx    x16, x0, #4, #8
    add     x17, x25, x17, lsl #2
    sub     w16, w16, #1
    tbnz    w16, #31, 3f
2:
    .if \load
    ldr     d0, [x15], #8
    str     d0, [x17], #8
    .else
    ldr     d0, [x17], #8
    str     d0, [x15], #8
    .endif
    sub     w16, w16, #2
    tbz     w16, #31, 2b
3:  tbz     w16, #0, 4f                 // -1: one word is left
    .if \load
    ldr     s0, [x15]
    str     s0, [x17]
    .else
    ldr     s0, [x17]
    str     s0, [x15]
    .endif
4:
.endm

// Defines the body `name`, which needs the floating-point environment of the guest.
.macro C_DEFINE_FLOAT name, op, args:vararg
    .set    c_float_\name, 1
    .macro C_\name
    lsr     x17, x0, #32
    \op     \args
    .endm
.endm
.macro C_DEFINE_VFP name, op, args:vararg
    .macro C_\name
    lsr     x17, x0, #32
    \op     \args
    .endm
.endm

.macro C_DEFINE_ELEMENTS name, r, sh
    C_DEFINE_VFP \name\()_LOAD, C_VFP_LOAD, \r, \sh
    C_DEFINE_VFP \name\()_LOAD_A, C_VFP_LOAD_ABSOLUTE, \r, \sh
    C_DEFINE_VFP \name\()_STORE, C_VFP_STORE, \r, \sh
    C_DEFINE_VFP \name\()_STORE_D, C_VFP_STORE_LAST, \r, \sh
    .irp suffix, ,N,M
    C_DEFINE_FLOAT \name\()_ADD\suffix, VFP_ELEMENT_A\suffix, 0, \r, \sh
    C_DEFINE_FLOAT \name\()_SUB\suffix, VFP_ELEMENT_B\suffix, 0, \r, \sh
    C_DEFINE_FLOAT \name\()_MUL\suffix, VFP_ELEMENT_M\suffix, 0, \r, \sh
    .endr
    .irp suffix, ,N,M,D
    C_DEFINE_FLOAT \name\()_MLA\suffix, VFP_ELEMENT_F\suffix, 0, \r, \sh
    C_DEFINE_FLOAT \name\()_MLS\suffix, VFP_ELEMENT_X\suffix, 0, \r, \sh
    .endr
    C_DEFINE_FLOAT VNMUL_\name, VFP_BINARY_OP, \r, \sh, fnmul
    C_DEFINE_FLOAT VNMLA_\name, VFP_NEGATED_SUM_OP, \r, \sh, fnmul
    C_DEFINE_FLOAT VNMLS_\name, VFP_NEGATED_SUM_OP, \r, \sh, fmul
    C_DEFINE_FLOAT VDIV_\name, VFP_BINARY_OP, \r, \sh, fdiv
    C_DEFINE_FLOAT VCMP_\name, C_VCMP, \r, \sh, fcmp
    C_DEFINE_FLOAT VCMPE_\name, C_VCMP, \r, \sh, fcmpe
    C_DEFINE_FLOAT VCMPF_\name, C_VCMPF, \r, \sh, fcmp, none
    C_DEFINE_FLOAT VCMPFE_\name, C_VCMPF, \r, \sh, fcmpe, none
    C_DEFINE_FLOAT VCMPF_\name\()_N, C_VCMPF, \r, \sh, fcmp, n
    C_DEFINE_FLOAT VCMPFE_\name\()_N, C_VCMPF, \r, \sh, fcmpe, n
    C_DEFINE_FLOAT VCMPF_\name\()_M, C_VCMPF, \r, \sh, fcmp, m
    C_DEFINE_FLOAT VCMPFE_\name\()_M, C_VCMPF, \r, \sh, fcmpe, m
    C_DEFINE_FLOAT VCMPB_\name, C_VCMPB, \r, \sh, fcmp, none
    C_DEFINE_FLOAT VCMPBE_\name, C_VCMPB, \r, \sh, fcmpe, none
    C_DEFINE_FLOAT VCMPB_\name\()_N, C_VCMPB, \r, \sh, fcmp, n
    C_DEFINE_FLOAT VCMPBE_\name\()_N, C_VCMPB, \r, \sh, fcmpe, n
    C_DEFINE_FLOAT VCMPB_\name\()_M, C_VCMPB, \r, \sh, fcmp, m
    C_DEFINE_FLOAT VCMPBE_\name\()_M, C_VCMPB, \r, \sh, fcmpe, m
.endm
    C_DEFINE_ELEMENTS S, s, 2
    C_DEFINE_ELEMENTS D, d, 3
    C_DEFINE_VFP VMOV_S, VFP_UNARY_OP, s0, 2, s0, 2
    C_DEFINE_VFP VMOV_D, VFP_UNARY_OP, d0, 3, d0, 3
    C_DEFINE_VFP VABS_S, VFP_UNARY_OP, s0, 2, s0, 2, "fabs s0, s0"
    C_DEFINE_VFP VABS_D, VFP_UNARY_OP, d0, 3, d0, 3, "fabs d0, d0"
    C_DEFINE_VFP VNEG_S, VFP_UNARY_OP, s0, 2, s0, 2, "fneg s0, s0"
    C_DEFINE_VFP VNEG_D, VFP_UNARY_OP, d0, 3, d0, 3, "fneg d0, d0"
    C_DEFINE_VFP VMOV_S_0, VFP_UNARY_0_OP, s0, 2, s0, 2
    C_DEFINE_VFP VMOV_D_0, VFP_UNARY_0_OP, d0, 3, d0, 3
    C_DEFINE_VFP VABS_S_0, VFP_UNARY_0_OP, s0, 2, s0, 2, "fabs s0, s0"
    C_DEFINE_VFP VABS_D_0, VFP_UNARY_0_OP, d0, 3, d0, 3, "fabs d0, d0"
    C_DEFINE_VFP VNEG_S_0, VFP_UNARY_0_OP, s0, 2, s0, 2, "fneg s0, s0"
    C_DEFINE_VFP VNEG_D_0, VFP_UNARY_0_OP, d0, 3, d0, 3, "fneg d0, d0"
    C_DEFINE_FLOAT VSQRT_S, VFP_UNARY_OP, s0, 2, s0, 2, "fsqrt s0, s0"
    C_DEFINE_FLOAT VSQRT_D, VFP_UNARY_OP, d0, 3, d0, 3, "fsqrt d0, d0"
    C_DEFINE_FLOAT VCVT_DS, VFP_UNARY_OP, s0, 2, d0, 3, "fcvt d0, s0"
    C_DEFINE_FLOAT VCVT_SD, VFP_UNARY_OP, d0, 3, s0, 2, "fcvt s0, d0"
    C_DEFINE_FLOAT VCVT_S_S32, VFP_UNARY_OP, s0, 2, s0, 2, "scvtf s0, s0"
    C_DEFINE_FLOAT VCVT_S_U32, VFP_UNARY_OP, s0, 2, s0, 2, "ucvtf s0, s0"
    C_DEFINE_FLOAT VCVT_D_S32, VFP_UNARY_OP, s0, 2, d0, 3, "sshll v0.2d, v0.2s, #0", "scvtf d0, d0"
    C_DEFINE_FLOAT VCVT_D_U32, VFP_UNARY_OP, s0, 2, d0, 3, "ucvtf d0, d0"
    C_DEFINE_FLOAT VCVT_S32_S, VFP_UNARY_OP, s0, 2, s0, 2, "fcvtzs s0, s0"
    C_DEFINE_FLOAT VCVT_U32_S, VFP_UNARY_OP, s0, 2, s0, 2, "fcvtzu s0, s0"
    C_DEFINE_FLOAT VCVT_S32_D, VFP_UNARY_OP, d0, 3, w16, 2, "fcvtzs w16, d0"
    C_DEFINE_FLOAT VCVT_U32_D, VFP_UNARY_OP, d0, 3, w16, 2, "fcvtzu w16, d0"
    C_DEFINE_FLOAT VSQRT_S_0, VFP_UNARY_0_OP, s0, 2, s0, 2, "fsqrt s0, s0"
    C_DEFINE_FLOAT VSQRT_D_0, VFP_UNARY_0_OP, d0, 3, d0, 3, "fsqrt d0, d0"
    C_DEFINE_FLOAT VCVT_DS_0, VFP_UNARY_0_OP, s0, 2, d0, 3, "fcvt d0, s0"
    C_DEFINE_FLOAT VCVT_SD_0, VFP_UNARY_0_OP, d0, 3, s0, 2, "fcvt s0, d0"
    C_DEFINE_FLOAT VCVT_S32_S_0, VFP_UNARY_0_OP, s0, 2, s0, 2, "fcvtzs s0, s0"
    C_DEFINE_FLOAT VCVT_U32_S_0, VFP_UNARY_0_OP, s0, 2, s0, 2, "fcvtzu s0, s0"
    C_DEFINE_FLOAT VCVT_S32_D_0, VFP_UNARY_0_OP, d0, 3, w16, 2, "fcvtzs w16, d0"
    C_DEFINE_FLOAT VCVT_U32_D_0, VFP_UNARY_0_OP, d0, 3, w16, 2, "fcvtzu w16, d0"
    C_DEFINE_VFP VIMM_S, VIMM_S_OP
    C_DEFINE_VFP VIMM_D, VIMM_D_OP
    C_DEFINE_VFP VFLAGS, VFLAGS_OP
    C_DEFINE_VFP VBLOCK_LD, C_VBLOCK, 1
    C_DEFINE_VFP VBLOCK_ST, C_VBLOCK, 0
    C_DEFINE_VFP VBLOCK_STD, C_VBLOCK, 0

// ---- Entry, exits, slow path ---------------------------------------------------------------------------------

.macro C_LOAD_STATUS
    ldr     w16, [x25, #FA_CTX_NZCV]
    and     w16, w16, #0xf0000000
    msr     nzcv, x16
    ldr     x21, [x25, #FA_CTX_BUDGET]
    ldr     x27, [x25, #FA_CTX_VFP_ACTIVE]
.endm

    .p2align 4
fa_c_slow:
    STORE_STATUS
    mov     x0, x25
    mov     x1, x19
    bl      SYMBOL(fastarm_slow_exec)
    cbz     x0, fa_c_stopped
    ldr     x23, [x25, #FA_CTX_DIRECT_BASE]
    mov     x19, x0
    ldr     d0, [x25, #FA_CTX_VFP_RESULT]
    ldr     x23, [x23]
    C_LOAD_STATUS
    C_NEXT
fa_c_stopped:
    ldr     x27, [x25, #FA_CTX_VFP_ACTIVE]
    mov     w16, #FA_EXIT_STOP
    b       fa_return

fa_c_helper:
    STORE_STATUS
    lsr     x1, x0, #32
    mov     x0, x25
    bl      SYMBOL(fastarm_helper_exec)
    mov     w4, w0
    C_LOAD_STATUS
    tbz     w4, #0, fa_c_slow
    C_NEXT

fa_c_vmsr:                                  // w17 = new FPSCR
    and     w16, w17, #(7 << 16)
    cbnz    w16, fa_c_slow
    SET_FPSCR
    C_NEXT

fa_c_vfp_start:
    START_VFP
    ldr     x0, [x19]
    C_DISPATCH

fa_c_store_exclusive:
    STORE_EXCLUSIVE
    C_WRITE_T w15
    C_NEXT
9:  b       fa_c_slow

fa_c_guard_failed:                          // target in x15
    ldr     x17, [x19, #8]
    lsr     w16, w17, #16
    tbnz    x17, #32, 1f
    mov     w17, w16
    b       fa_c_indirect
1:  sub     x21, x21, x16
    mov     w16, #FA_EXIT_GUARD
    str     x15, [x25, #FA_CTX_TEMP]
    b       fa_c_leave
fa_c_exit_indirect:
    mov     w16, #FA_EXIT_INDIRECT
    str     x15, [x25, #FA_CTX_TEMP]
    b       fa_c_leave
fa_c_exit_budget:
    and     x19, x19, #-2
    mov     w16, #FA_EXIT_BUDGET
fa_c_leave:
    STORE_STATUS
    b       fa_return

    .p2align 4
fa_c_indirect:                              // target in x15, retired instructions in x17
    eor     w16, w15, w15, lsr #FA_JUMP_CACHE_FOLD
    ubfx    x16, x16, #1, #FA_JUMP_CACHE_BITS
    sub     x21, x21, x17
    ldr     x16, [x24, x16, lsl #3]
    eor     w4, w16, w15
    cbnz    w4, fa_c_exit_indirect
    add     x19, x24, x16, lsr #32
    b       fa_c_enter

    .p2align 4
fa_c_enter:                                 // x19 = target as in JumpEntry::entry
    tbnz    x21, #63, fa_c_exit_budget
    tbz     x19, #0, fa_c_specialised
    sub     x19, x19, #1
    b       fa_c_trace
fa_c_start:
    C_LOAD_STATUS
fa_c_trace:                                 // x19 = header
    C_NEXT
fa_c_specialised:
    mov     x28, x19
    RELOAD_GUEST
    NEXT

// Back from C_CALL.
.macro RETURN_BODY
    SPILL_GUEST
    C_NEXT
.endm

    FAMILY0 RETURN, RETURN_BODY

// ---- Handlers ------------------------------------------------------------------------------------------------

// The branch at x19 + offset. The usual case has its own dispatch, for the host's prediction.
.macro C_TAKE offset
    ldp     w16, w17, [x19, #(\offset + 8)]
    .if     \offset
    add     x19, x19, #\offset
    .endif
    sub     x21, x21, x16, lsr #16
    add     x19, x19, w17, sxtw
    tbnz    x21, #63, 1f
    tbz     x19, #0, 1f
    ldr     x0, [x19, #7]!
    C_DISPATCH
1:  b       fa_c_enter
.endm

.macro C_TAILS_OF id
    .ifdef  Lc_has_skip_\id
Lc_skip_\id:
    ubfx    x4, x0, #32, #16
    add     x19, x19, x4
    ldr     x0, [x19, #(Lc_offset_\id + 8)]!
    C_DISPATCH
    .endif
    .ifdef  Lc_has_branch_\id
Lc_branch_\id:
    C_TAKE  Lc_offset_\id
    .endif
    .ifdef  Lc_has_guard_\id
Lc_guard_\id:
    add     x19, x19, #Lc_offset_\id
    b       fa_c_guard_failed
    .endif
    .ifdef  Lc_has_fault_\id
Lc_fault_\id:
    add     x19, x19, #Lc_offset_\id
    b       fa_c_slow
    .endif
.endm
.macro C_TAILS
    .altmacro
    C_TAILS_OF %c_id
    .noaltmacro
.endm

.macro C_HANDLER types:vararg
    TABLE_ENTRY
    .set    c_ends, 0
    .set    c_float, 0
    .set    c_first, 1
    .set    c_first_id, c_id
    .set    c_offset, 0
    .set    c_step, 8
    C_PLAIN
    .irp    type, \types
    .ifdef  c_float_\type
    .set    c_float, 1
    .endif
    .endr
    .if     c_float
    cbz     w27, 6f
    .endif
    .irp    type, \types
    .ifdef  c_modifier_\type
    C_MODIFIER_\type
    .else
    .if     !c_first
    C_FETCH
    .endif
    .set    c_first, 0
    C_\type
    C_PLAIN
    .set    c_id, c_id + 1
    .endif
    .endr
    .if     !c_ends
    C_NEXT
    .endif
    .if     c_float
6:  b       fa_c_vfp_start
    .endif
    .set    c_last_id, c_id
    .set    c_id, c_first_id
    .rept   8
    .if     c_id < c_last_id
    C_TAILS
    .set    c_id, c_id + 1
    .endif
    .endr
.endm

    .globl SYMBOL(fastarm_arm64_compact)
    CONST_SECTION
    .p2align 2
SYMBOL(fastarm_arm64_compact):
    .popsection
#define FASTARM_SHAPE(...) C_HANDLER __VA_ARGS__
#include "compact_shapes.def"
#undef FASTARM_SHAPE
