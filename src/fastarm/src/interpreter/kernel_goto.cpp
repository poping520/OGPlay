#include "kernel_cpp.h"

// Computed-goto dispatch: one function, one indirect branch per handler, guest registers in Context.
namespace fastarm {
namespace {

using namespace cpp_kernel;

void RunGoto(Context* ctx) {
    static const void* const kHandlers[] = {
#define FASTARM_OP(name, arity) &&L_##name,
#include "micro_ops.def"
#undef FASTARM_OP
        &&L_BCC_0, &&L_BCC_1, &&L_BCC_2, &&L_BCC_3,  &&L_BCC_4,  &&L_BCC_5,  &&L_BCC_6,
        &&L_BCC_7, &&L_BCC_8, &&L_BCC_9, &&L_BCC_10, &&L_BCC_11, &&L_BCC_12, &&L_BCC_13,
    };
    std::uint64_t* ip = ctx->ip;
    std::uint64_t w = 0;
    std::int64_t budget = ctx->budget;
    std::uint32_t n = 0;
    std::uint32_t z = 0;
    std::uint32_t c = 0;
    std::uint32_t v = 0;
    UnpackFlags(ctx->nzcv, n, z, c, v);

#define DISPATCH(step)                                                                                                 \
    do {                                                                                                               \
        ip += (step);                                                                                                  \
        w = *ip;                                                                                                       \
        goto* kHandlers[w & 0xFF];                                                                                     \
    } while (false)
#define NEXT DISPATCH(1)
#define NEXT_AFTER_SLOT DISPATCH(2)
#define HANDLER(name) L_##name:
#define GO(name) goto L_##name
#define LEAVE(reason)                                                                                                  \
    do {                                                                                                               \
        ctx->exit = (reason);                                                                                          \
        ctx->ip = ip;                                                                                                  \
        ctx->budget = budget;                                                                                          \
        ctx->nzcv = PackFlags(ctx->nzcv, n, z, c, v);                                                                  \
        return;                                                                                                        \
    } while (false)

    NEXT;
#include "kernel_cpp.inc"
}

}  // namespace

const Kernel& GotoKernel() noexcept {
    static constexpr Kernel kKernel{false, Encode, nullptr, RunGoto};
    return kKernel;
}

}  // namespace fastarm
