// Handler bodies shared by the two C++ kernels. The including file defines:
//   HANDLER(name)  opens a handler; NEXT / NEXT_AFTER_SLOT continue at ip + 1 / ip + 2
//   GO(name)       transfers to another handler with the same state; LEAVE(reason) leaves the kernel
// Live state: ctx, ip, w (current op word), budget, and flags as n (bit 31), z (zero = set), c (0/1), v (bit 31).

#define OP_A ((w >> 8) & 0xFF)
#define OP_B ((w >> 16) & 0xFF)
#define OP_C ((w >> 24) & 0xFF)
#define OP_IMM static_cast<std::uint32_t>(w >> 32)
#define R(index) ctx->regs[index]
#define RA R(OP_A)
#define RB R(OP_B)
#define RC R(OP_C)
#define RT ctx->regs[15]

#define SET_ADD_FLAGS(x, y, r)                                                                                         \
    n = z = (r);                                                                                                       \
    c = (r) < (x);                                                                                                     \
    v = ~((x) ^ (y)) & ((x) ^ (r));
#define SET_SUB_FLAGS(x, y, r)                                                                                         \
    n = z = (r);                                                                                                       \
    c = (x) >= (y);                                                                                                    \
    v = ((x) ^ (y)) & ((x) ^ (r));

#define BINARY(name, expression)                                                                                       \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t x = RB;                                                                                    \
        const std::uint32_t y = RC;                                                                                    \
        RA = (expression);                                                                                             \
        NEXT;                                                                                                          \
    }
#define BINARY_IMM(name, expression)                                                                                   \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t x = RB;                                                                                    \
        const std::uint32_t y = OP_IMM;                                                                                \
        RA = (expression);                                                                                             \
        NEXT;                                                                                                          \
    }

BINARY(ADD, x + y)
BINARY(SUB, x - y)
BINARY(AND, x& y)
BINARY(ORR, x | y)
BINARY(EOR, x ^ y)
BINARY(BIC, x & ~y)
BINARY(MUL, x* y)
BINARY_IMM(ADDI, x + y)
BINARY_IMM(RSBI, y - x)
BINARY_IMM(ANDI, x& y)
BINARY_IMM(ORRI, x | y)
BINARY_IMM(EORI, x ^ y)
BINARY_IMM(LSLI, x << y)
BINARY_IMM(LSRI, x >> y)
BINARY_IMM(ASRI, static_cast<std::uint32_t>(static_cast<std::int32_t>(x) >> y))
BINARY_IMM(RORI, std::rotr(x, static_cast<int>(y)))
BINARY_IMM(UBFX, (x << (y & 31)) >> (y >> 8))
BINARY_IMM(SBFX, static_cast<std::uint32_t>(static_cast<std::int32_t>(x << (y & 31)) >> (y >> 8)))

#define ARITHMETIC(name, left, right, SET, op)                                                                         \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t x = left;                                                                                  \
        const std::uint32_t y = right;                                                                                 \
        const std::uint32_t r = x op y;                                                                                \
        SET(x, y, r)                                                                                                   \
        RA = r;                                                                                                        \
        NEXT;                                                                                                          \
    }

ARITHMETIC(ADDS, RB, RC, SET_ADD_FLAGS, +)
ARITHMETIC(SUBS, RB, RC, SET_SUB_FLAGS, -)
ARITHMETIC(ADDSI, RB, OP_IMM, SET_ADD_FLAGS, +)
ARITHMETIC(SUBSI, RB, OP_IMM, SET_SUB_FLAGS, -)
ARITHMETIC(RSBSI, OP_IMM, RB, SET_SUB_FLAGS, -)

#define CARRY_OP(name, left, right, s)                                                                                 \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t x = left;                                                                                  \
        const std::uint32_t y = right;                                                                                 \
        const std::uint64_t wide = std::uint64_t{x} + y + c;                                                           \
        const auto r = static_cast<std::uint32_t>(wide);                                                               \
        if constexpr (s) {                                                                                             \
            n = z = r;                                                                                                 \
            c = static_cast<std::uint32_t>(wide >> 32);                                                                \
            v = ~(x ^ y) & (x ^ r);                                                                                    \
        }                                                                                                              \
        RA = r;                                                                                                        \
        NEXT;                                                                                                          \
    }

CARRY_OP(ADC, RB, RT, false)
CARRY_OP(SBC, RB, ~RT, false)
CARRY_OP(RSC, ~RB, RT, false)
CARRY_OP(ADCS, RB, RT, true)
CARRY_OP(SBCS, RB, ~RT, true)
CARRY_OP(RSCS, ~RB, RT, true)

#define SIMPLE(name, statement)                                                                                        \
    HANDLER(name) {                                                                                                    \
        statement;                                                                                                     \
        NEXT;                                                                                                          \
    }

SIMPLE(MOVCC, if (Condition(static_cast<unsigned>(OP_B), n, z, c, v)) RA = RC)
SIMPLE(CSELI, if (Condition(static_cast<unsigned>(OP_B), n, z, c, v)) RA = OP_IMM)
SIMPLE(MOV, RA = RB)
SIMPLE(MVN, RA = ~RB)
SIMPLE(MOVI, RA = OP_IMM)
SIMPLE(RRX, RA = (RB >> 1) | (c << 31))
SIMPLE(LSLR, const std::uint32_t s = RB & 0xFF; RT = s < 32 ? RA << s : 0)
SIMPLE(LSRR, const std::uint32_t s = RB & 0xFF; RT = s < 32 ? RA >> s : 0)
SIMPLE(ASRR, const std::uint32_t s = RB & 0xFF;
       RT = static_cast<std::uint32_t>(static_cast<std::int32_t>(RA) >> (s < 32 ? s : 31)))
SIMPLE(RORR, RT = std::rotr(RA, static_cast<int>(RB & 31)))
SIMPLE(ADDSH, RT = RA + (RB << OP_IMM))
SIMPLE(SUBSH, RT = RA - (RB << OP_IMM))
SIMPLE(UMULL, ctx->temp = std::uint64_t{RA} * RB)
SIMPLE(SMULL, ctx->temp = static_cast<std::uint64_t>(std::int64_t{static_cast<std::int32_t>(RA)} *
                                                     static_cast<std::int32_t>(RB)))
SIMPLE(SPLIT, RA = static_cast<std::uint32_t>(ctx->temp); RB = static_cast<std::uint32_t>(ctx->temp >> 32))
SIMPLE(ACCSPLIT, const std::uint64_t sum = ((std::uint64_t{RB} << 32) | RA) + ctx->temp;
       RA = static_cast<std::uint32_t>(sum); RB = static_cast<std::uint32_t>(sum >> 32))
SIMPLE(UXTB, RA = RB & 0xFF)
SIMPLE(UXTH, RA = RB & 0xFFFF)
SIMPLE(SXTB, RA = static_cast<std::uint32_t>(static_cast<std::int8_t>(RB)))
SIMPLE(SXTH, RA = static_cast<std::uint32_t>(static_cast<std::int16_t>(RB)))
SIMPLE(CLZ, RA = static_cast<std::uint32_t>(std::countl_zero(RB)))
SIMPLE(REV, RA = ReverseBytes(RB))
SIMPLE(REV16, RA = std::rotr(ReverseBytes(RB), 16))
SIMPLE(REVSH, RA = static_cast<std::uint32_t>(static_cast<std::int32_t>(ReverseBytes(RB)) >> 16))
SIMPLE(RBIT, RA = ReverseBits(RB))
SIMPLE(MULXY, RT = static_cast<std::uint32_t>((static_cast<std::int32_t>(RA << (OP_IMM & 31)) >> 16) *
                                              (static_cast<std::int32_t>(RB << (OP_IMM >> 8)) >> 16)))
SIMPLE(MULWY, RT = static_cast<std::uint32_t>((std::int64_t{static_cast<std::int32_t>(RA)} *
                                               (static_cast<std::int32_t>(RB << OP_IMM) >> 16)) >>
                                              16))
#define SATURATE(name, low, high)                                                                                      \
    HANDLER(name) {                                                                                                    \
        const std::int32_t x = static_cast<std::int32_t>(RB) >> (OP_IMM & 31);                                         \
        const auto limit = static_cast<std::int32_t>((1U << (OP_IMM >> 8)) - 1);                                       \
        const std::int32_t r = x > (high) ? (high) : x < (low) ? (low) : x;                                            \
        if (r != x) ctx->nzcv |= 1U << 27;                                                                             \
        RA = static_cast<std::uint32_t>(r);                                                                            \
        NEXT;                                                                                                          \
    }
SATURATE(SSAT, ~limit, limit)
SATURATE(USAT, 0, limit)
SIMPLE(ADDQ, const std::uint32_t x = RB; const std::uint32_t y = RT; const std::uint32_t r = x + y;
       if (((~(x ^ y) & (x ^ r)) >> 31) != 0) ctx->nzcv |= 1U << 27; RA = r)
SIMPLE(HIGH, RA = static_cast<std::uint32_t>(ctx->temp >> 32))
SIMPLE(NZ, n = z = RA)
SIMPLE(NZ0, n = z = RA)
SIMPLE(TSTI, n = z = RA & OP_IMM)
SIMPLE(TSTI0, n = z = RA & OP_IMM)
SIMPLE(SETC, c = (RA >> OP_IMM) & 1)
SIMPLE(SETCI, c = OP_IMM)

// Single transfers. Word and halfword accesses must be naturally aligned, so they cannot cross a page.
#define LOAD(name, type, address_expression, writeback)                                                                \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t address = address_expression;                                                              \
        const std::uintptr_t bias = ctx->read_table[address >> AddressSpace::kPageBits];                               \
        if (bias == 0 || (address & (sizeof(type) - 1)) != 0) [[unlikely]]                                             \
            GO(SLOW);                                                                                                  \
        const std::uint32_t value = static_cast<std::uint32_t>(LoadAligned<type>(bias + address));                     \
        RA = value;                                                                                                    \
        writeback;                                                                                                     \
        NEXT;                                                                                                          \
    }
#define STORE(name, type, address_expression, writeback)                                                               \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t address = address_expression;                                                              \
        const std::uintptr_t bias = ctx->write_table[address >> AddressSpace::kPageBits];                              \
        if (bias == 0 || (address & (sizeof(type) - 1)) != 0) [[unlikely]]                                             \
            GO(SLOW);                                                                                                  \
        StoreAligned<type>(bias + address, static_cast<type>(RA));                                                     \
        writeback;                                                                                                     \
        NEXT;                                                                                                          \
    }

#define INDEX static_cast<std::uint32_t>(std::rotr(std::uint64_t{RC}, static_cast<int>(OP_IMM)))
LOAD(LDR_R, GuestWord, RB + INDEX, )
LOAD(LDRB_R, GuestByte, RB + INDEX, )
STORE(STR_R, GuestWord, RB + INDEX, )
LOAD(LDR_I, GuestWord, RB + OP_IMM, )
LOAD(LDRB_I, GuestByte, RB + OP_IMM, )
LOAD(LDRH_I, GuestHalf, RB + OP_IMM, )
LOAD(LDRSB_I, GuestSignedByte, RB + OP_IMM, )
LOAD(LDRSH_I, GuestSignedHalf, RB + OP_IMM, )
STORE(STR_I, GuestWord, RB + OP_IMM, )
STORE(STRB_I, GuestByte, RB + OP_IMM, )
STORE(STRH_I, GuestHalf, RB + OP_IMM, )
LOAD(LDR_POST, GuestWord, RB, RB = address + OP_IMM)
LOAD(LDRB_POST, GuestByte, RB, RB = address + OP_IMM)
STORE(STR_POST, GuestWord, RB, RB = address + OP_IMM)
STORE(STRB_POST, GuestByte, RB, RB = address + OP_IMM)
LOAD(LDR_PRE, GuestWord, RB + OP_IMM, RB = address)
LOAD(LDRB_PRE, GuestByte, RB + OP_IMM, RB = address)
STORE(STR_PRE, GuestWord, RB + OP_IMM, RB = address)
STORE(STRB_PRE, GuestByte, RB + OP_IMM, RB = address)

#define GROUP(name, table)                                                                                             \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t imm = OP_IMM;                                                                              \
        const std::uint32_t address = RA + static_cast<std::uint32_t>(static_cast<std::int16_t>(imm));                 \
        const std::uint32_t last = address + (imm >> 16);                                                              \
        const std::uintptr_t bias = ctx->table[address >> AddressSpace::kPageBits];                                    \
        if (bias == 0 || (address & 3) != 0 || ((address ^ last) >> AddressSpace::kPageBits) != 0) [[unlikely]]        \
            GO(SLOW);                                                                                                  \
        ctx->temp = bias + address;                                                                                    \
        NEXT;                                                                                                          \
    }

GROUP(GROUP_R, read_table)
GROUP(GROUP_W, write_table)
SIMPLE(LDP, RA = LoadAligned<GuestWord>(ctx->temp); RB = LoadAligned<GuestWord>(ctx->temp + 4); ctx->temp += 8)
SIMPLE(STP, StoreAligned<GuestWord>(ctx->temp, RA); StoreAligned<GuestWord>(ctx->temp + 4, RB); ctx->temp += 8)
SIMPLE(LDR1, RA = LoadAligned<GuestWord>(ctx->temp); ctx->temp += 4)
SIMPLE(STR1, StoreAligned<GuestWord>(ctx->temp, RA); ctx->temp += 4)

#define TAKE_BRANCH                                                                                                    \
    const std::uint64_t slot = ip[1];                                                                                  \
    ip += static_cast<std::int32_t>(slot >> 32) / 8;                                                                   \
    budget -= static_cast<std::uint32_t>(slot);                                                                        \
    if (budget < 0) [[unlikely]]                                                                                       \
        LEAVE(FA_EXIT_BUDGET);                                                                                         \
    NEXT

#define INDIRECT(target_expression, count)                                                                             \
    const std::uint32_t target = target_expression;                                                                    \
    budget -= static_cast<std::int64_t>(count);                                                                        \
    const JumpEntry entry = ctx->jump_cache[JumpSlot(target)];                                                         \
    if (entry.pc != target) [[unlikely]] {                                                                             \
        ctx->temp = target;                                                                                            \
        LEAVE(FA_EXIT_INDIRECT);                                                                                       \
    }                                                                                                                  \
    ip = reinterpret_cast<std::uint64_t*>(ctx->jump_cache) + entry.entry / 8;                                          \
    if (budget < 0) [[unlikely]]                                                                                       \
        LEAVE(FA_EXIT_BUDGET);                                                                                         \
    NEXT

HANDLER(BXR) {
    INDIRECT(RA, OP_IMM);
}

HANDLER(GUARD) {
    if (RA == OP_IMM) [[likely]]
        NEXT_AFTER_SLOT;
    if ((ip[1] >> 32) != 0) [[unlikely]] {
        budget -= static_cast<std::uint32_t>(ip[1]);
        ctx->temp = RA;
        LEAVE(FA_EXIT_GUARD);
    }
    INDIRECT(RA, ip[1]);
}

HANDLER(SKIP) {
    if (!Condition(static_cast<unsigned>(OP_A), n, z, c, v)) ip += OP_IMM / 8;
    NEXT;
}

HANDLER(JUMP) {
    TAKE_BRANCH;
}

// BCC is encoded per condition, so each one has its own dispatch.
#define BRANCH_IF(name, condition)                                                                                     \
    HANDLER(name) {                                                                                                    \
        if (!(condition)) NEXT_AFTER_SLOT;                                                                             \
        TAKE_BRANCH;                                                                                                   \
    }

BRANCH_IF(CBZ, RA == 0)
BRANCH_IF(CBNZ, RA != 0)
BRANCH_IF(BCC_0, z == 0)
BRANCH_IF(BCC_1, z != 0)
BRANCH_IF(BCC_2, c != 0)
BRANCH_IF(BCC_3, c == 0)
BRANCH_IF(BCC_4, (n >> 31) != 0)
BRANCH_IF(BCC_5, (n >> 31) == 0)
BRANCH_IF(BCC_6, (v >> 31) != 0)
BRANCH_IF(BCC_7, (v >> 31) == 0)
BRANCH_IF(BCC_8, c != 0 && z != 0)
BRANCH_IF(BCC_9, c == 0 || z == 0)
BRANCH_IF(BCC_10, ((n ^ v) >> 31) == 0)
BRANCH_IF(BCC_11, ((n ^ v) >> 31) != 0)
BRANCH_IF(BCC_12, z != 0 && ((n ^ v) >> 31) == 0)
BRANCH_IF(BCC_13, z == 0 || ((n ^ v) >> 31) != 0)

HANDLER(BCC) {
#ifdef _MSC_VER
    __assume(false);
#else
    __builtin_unreachable();
#endif
}

HANDLER(LINK) {
    LEAVE(FA_EXIT_LINK);
}

HANDLER(HELPER) {
    ctx->nzcv = PackFlags(ctx->nzcv, n, z, c, v);
    if (!fastarm_helper_exec(ctx, OP_IMM)) [[unlikely]]
        GO(SLOW);
    UnpackFlags(ctx->nzcv, n, z, c, v);
    NEXT;
}

HANDLER(SLOW) {
    ctx->budget = budget;
    ctx->nzcv = PackFlags(ctx->nzcv, n, z, c, v);
    std::uint64_t* const resumed = fastarm_slow_exec(ctx, ip);
    if (resumed == nullptr) {
        ctx->exit = FA_EXIT_STOP;
        return;
    }
    ip = resumed;
    budget = ctx->budget;
    UnpackFlags(ctx->nzcv, n, z, c, v);
    NEXT;
}

#if defined(_M_X64) || defined(__x86_64__)
HANDLER(X_LDREX) {
    if (!LoadExclusive(*ctx, RB + OP_IMM, RA)) [[unlikely]]
        GO(SLOW);
    NEXT;
}

HANDLER(X_STREX) {
    if (!StoreExclusive(*ctx, RB + OP_IMM, RC, RA)) [[unlikely]]
        GO(SLOW);
    NEXT;
}

SIMPLE(X_CLREX, ctx->exclusive.size = 0)
SIMPLE(X_BARRIER, std::atomic_thread_fence(std::memory_order_seq_cst))
SIMPLE(X_TLS, RA = ctx->state.thread_pointer)
SIMPLE(X_FLAGS, UnpackFlags(ctx->fpscr_nzcv, n, z, c, v))
SIMPLE(X_VMRS, RA = ReadFpscr(*ctx))

HANDLER(X_VMSR) {
    if (RA & kFpscrLength) [[unlikely]]
        GO(SLOW);
    WriteFpscr(*ctx, RA);
    NEXT;
}

#define FP(index) ctx->vfp.regs[index]
SIMPLE(X_GET, RA = FP(OP_B))
SIMPLE(X_PUT, FP(OP_B) = RA)
SIMPLE(X_GET2, RA = FP(OP_B); RC = FP(OP_B + 1))
SIMPLE(X_PUT2, FP(OP_B) = RA; FP(OP_B + 1) = RC)

// GROUP_R/W checked the entire block. Writeback, if any, follows this op.
HANDLER(X_LDM) {
    for (unsigned i = 0; i < OP_B; ++i)
        FP(OP_A + i) = LoadAligned<GuestWord>(ctx->temp + 4 * i);
    NEXT;
}

HANDLER(X_STM) {
    for (unsigned i = 0; i < OP_B; ++i)
        StoreAligned<GuestWord>(ctx->temp + 4 * i, FP(OP_A + i));
    NEXT;
}

#define FP_TRANSFER(name, table, wide, transfer)                                                                       \
    HANDLER(name) {                                                                                                    \
        const std::uint32_t address = RB + OP_IMM;                                                                     \
        const auto bias = ctx->table[address >> AddressSpace::kPageBits];                                              \
        if (!bias || (address & 3) ||                                                                                  \
            (wide && (address & (AddressSpace::kPageSize - 1)) > AddressSpace::kPageSize - 8)) [[unlikely]]            \
            GO(SLOW);                                                                                                  \
        transfer(0);                                                                                                   \
        if constexpr (wide) transfer(1);                                                                               \
        NEXT;                                                                                                          \
    }
#define READ_WORD(i) FP(OP_A + i) = LoadAligned<GuestWord>(bias + address + 4 * i)
#define WRITE_WORD(i) StoreAligned<GuestWord>(bias + address + 4 * i, FP(OP_A + i))
FP_TRANSFER(X_LDR_S, read_table, false, READ_WORD)
FP_TRANSFER(X_LDR_D, read_table, true, READ_WORD)
FP_TRANSFER(X_STR_S, write_table, false, WRITE_WORD)
FP_TRANSFER(X_STR_D, write_table, true, WRITE_WORD)
#undef READ_WORD
#undef WRITE_WORD
#undef FP_TRANSFER

// A slow instruction or a callback may have restored the host environment since the previous op.
#define SCALAR_ENV                                                                                                     \
    if (!(ctx->vfp_active & kScalar) && !EnterFp(*ctx, kScalar)) [[unlikely]]                                          \
    GO(SLOW)

#define SCALAR(name, F, expression, replay)                                                                            \
    HANDLER(name) {                                                                                                    \
        SCALAR_ENV;                                                                                                    \
        const auto bits = F::Raw(expression);                                                                          \
        if (replay<F>(bits)) [[unlikely]]                                                                              \
            GO(SLOW);                                                                                                  \
        F::Write(&FP(OP_A), bits);                                                                                     \
        NEXT;                                                                                                          \
    }

#define FP_BINARY(name, op, replay)                                                                                    \
    SCALAR(name##_S, Single, Single::op(Single::Load(&FP(OP_B)), Single::Load(&FP(OP_C))), replay)                     \
    SCALAR(name##_D, Double, Double::op(Double::Load(&FP(OP_B)), Double::Load(&FP(OP_C))), replay)

FP_BINARY(X_ADD, Add, IsNan)
FP_BINARY(X_SUB, Sub, IsNan)
FP_BINARY(X_MUL, Mul, ReplayRounded)
FP_BINARY(X_DIV, Div, ReplayRounded)
SCALAR(X_SQRT_S, Single, Single::Sqrt(Single::Load(&FP(OP_C))), IsNan)
SCALAR(X_SQRT_D, Double, Double::Sqrt(Double::Load(&FP(OP_C))), IsNan)
SCALAR(X_TO_SINGLE, Single, _mm_cvtsd_ss(_mm_setzero_ps(), Double::Load(&FP(OP_C))), ReplayRounded)
SCALAR(X_TO_DOUBLE, Double, _mm_cvtss_sd(_mm_setzero_pd(), Single::Load(&FP(OP_C))), IsNan)
#undef FP_BINARY
#undef SCALAR

// The product has its own rounding and exception check before the second operation.
#define ACCUMULATE(name, F, expression)                                                                                \
    HANDLER(name) {                                                                                                    \
        SCALAR_ENV;                                                                                                    \
        const auto product = F::Mul(F::Load(&FP(OP_B)), F::Load(&FP(OP_C)));                                           \
        if (ReplayRounded<F>(F::Raw(product))) [[unlikely]]                                                            \
            GO(SLOW);                                                                                                  \
        const auto bits = F::Raw(expression);                                                                          \
        if (IsNan<F>(bits)) [[unlikely]]                                                                               \
            GO(SLOW);                                                                                                  \
        F::Write(&FP(OP_A), bits);                                                                                     \
        NEXT;                                                                                                          \
    }

#define COMPARE(name, F, rhs)                                                                                          \
    HANDLER(name) {                                                                                                    \
        SCALAR_ENV;                                                                                                    \
        const auto x = F::Load(&FP(OP_A));                                                                             \
        const auto y = rhs;                                                                                            \
        if (F::Unordered(x, y)) [[unlikely]] {                                                                         \
            /* CMPUNORD raises invalid for signalling NaNs. VCMPE also raises it for quiet NaNs. */                    \
            if (OP_B) _mm_setcsr(_mm_getcsr() | 1);                                                                    \
            ctx->fpscr_nzcv = 0x30000000;                                                                              \
        } else {                                                                                                       \
            ctx->fpscr_nzcv = F::Equal(x, y) ? 0x60000000 : F::Less(x, y) ? 0x80000000 : 0x20000000;                   \
        }                                                                                                              \
        NEXT;                                                                                                          \
    }

#define SCALAR_OPS(F, suffix, zero)                                                                                    \
    ACCUMULATE(X_MLA_##suffix, F, F::Add(F::Load(&FP(OP_A)), product))                                                 \
    ACCUMULATE(X_MLS_##suffix, F, F::Sub(F::Load(&FP(OP_A)), product))                                                 \
    ACCUMULATE(X_NMLA_##suffix, F, F::Sub(F::Neg(F::Load(&FP(OP_A))), product))                                        \
    ACCUMULATE(X_NMLS_##suffix, F, F::Sub(product, F::Load(&FP(OP_A))))                                                \
    ACCUMULATE(X_NMUL_##suffix, F, F::Neg(product))                                                                    \
    COMPARE(X_CMP_##suffix, F, F::Load(&FP(OP_C)))                                                                     \
    COMPARE(X_CMPZ_##suffix, F, zero)                                                                                  \
    SIMPLE(X_MOV_##suffix, F::Write(&FP(OP_A), F::Read(&FP(OP_C))))                                                    \
    SIMPLE(X_ABS_##suffix, F::Write(&FP(OP_A), F::Read(&FP(OP_C)) & ~F::kSign))                                        \
    SIMPLE(X_NEG_##suffix, F::Write(&FP(OP_A), F::Read(&FP(OP_C)) ^ F::kSign))                                         \
    HANDLER(X_FROM_S32_##suffix) {                                                                                     \
        SCALAR_ENV;                                                                                                    \
        F::Write(&FP(OP_A), F::Raw(F::FromSigned(static_cast<std::int32_t>(FP(OP_C)))));                               \
        NEXT;                                                                                                          \
    }                                                                                                                  \
    HANDLER(X_FROM_U32_##suffix) {                                                                                     \
        SCALAR_ENV;                                                                                                    \
        F::Write(&FP(OP_A), F::Raw(F::FromUnsigned(FP(OP_C))));                                                        \
        NEXT;                                                                                                          \
    }                                                                                                                  \
    HANDLER(X_TO_S32_##suffix) {                                                                                       \
        SCALAR_ENV;                                                                                                    \
        const int value = F::ToSigned(F::Load(&FP(OP_C)));                                                             \
        if (value == INT32_MIN) [[unlikely]]                                                                           \
            GO(SLOW);                                                                                                  \
        FP(OP_A) = static_cast<std::uint32_t>(value);                                                                  \
        NEXT;                                                                                                          \
    }                                                                                                                  \
    HANDLER(X_TO_U32_##suffix) {                                                                                       \
        SCALAR_ENV;                                                                                                    \
        const auto x = F::Load(&FP(OP_C));                                                                             \
        /* Saturation raises IOC instead of IXC. Check before truncating even into 64 bits. */                         \
        if (IsNan<F>(F::Raw(x)) || !F::InRange(x)) [[unlikely]]                                                        \
            GO(SLOW);                                                                                                  \
        FP(OP_A) = F::ToUnsigned(x);                                                                                   \
        NEXT;                                                                                                          \
    }

SCALAR_OPS(Single, S, _mm_setzero_ps())
SCALAR_OPS(Double, D, _mm_setzero_pd())
SIMPLE(X_IMM_S, FP(OP_A) = OP_IMM)
SIMPLE(X_IMM_D, FP(OP_A) = 0; FP(OP_A + 1) = OP_IMM)
#undef SCALAR_OPS
#undef COMPARE
#undef ACCUMULATE
#undef SCALAR_ENV
#undef FP

HANDLER(X_VLD1) {
    if (!TransferNeon<true>(*ctx, OP_A, OP_B, OP_C, OP_IMM)) [[unlikely]]
        GO(SLOW);
    NEXT;
}

HANDLER(X_VST1) {
    if (!TransferNeon<false>(*ctx, OP_A, OP_B, OP_C, OP_IMM)) [[unlikely]]
        GO(SLOW);
    NEXT;
}

#define NEON_ARITHMETIC(name, q, scalar)                                                                               \
    HANDLER(name) {                                                                                                    \
        if (!NeonArithmetic<q, scalar>(*ctx, OP_A, OP_B, OP_C, static_cast<NeonOp>(OP_IMM))) [[unlikely]]              \
            GO(SLOW);                                                                                                  \
        NEXT;                                                                                                          \
    }
NEON_ARITHMETIC(X_NEON_D, false, false)
NEON_ARITHMETIC(X_NEON_Q, true, false)
NEON_ARITHMETIC(X_NEON_LANE_D, false, true)
NEON_ARITHMETIC(X_NEON_LANE_Q, true, true)
#undef NEON_ARITHMETIC
#endif
