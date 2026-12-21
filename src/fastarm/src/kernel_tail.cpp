#include "kernel_cpp.h"

// Handlers share one signature and rarely use all of it.
#pragma clang diagnostic ignored "-Wunused-parameter"

// Tail-call dispatch: one function per handler, hot state in argument registers, guest registers in Context.
#if __has_cpp_attribute(clang::musttail)

#if __has_attribute(preserve_none)
#define FASTARM_HANDLER_ABI __attribute__((preserve_none))
#else
#define FASTARM_HANDLER_ABI
#endif

namespace fastarm {
namespace {

using namespace cpp_kernel;

#define PARAMETERS                                                                                                     \
    Context *ctx, std::uint64_t *ip, std::uint64_t w, std::int64_t budget, std::uint32_t n, std::uint32_t z,           \
        std::uint32_t c, std::uint32_t v
#define ARGUMENTS ctx, ip, w, budget, n, z, c, v

using Handler = FASTARM_HANDLER_ABI void (*)(PARAMETERS);

#define FASTARM_OP(name, arity) FASTARM_HANDLER_ABI void H_##name(PARAMETERS);
#include "micro_ops.def"
#undef FASTARM_OP
#define FASTARM_CONDITIONS(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13)
#define DECLARE(index) FASTARM_HANDLER_ABI void H_BCC_##index(PARAMETERS);
FASTARM_CONDITIONS(DECLARE)
#undef DECLARE

constexpr Handler kHandlers[] = {
#define FASTARM_OP(name, arity) H_##name,
#include "micro_ops.def"
#undef FASTARM_OP
#define ENTRY(index) H_BCC_##index,
    FASTARM_CONDITIONS(ENTRY)
#undef ENTRY
};

#define DISPATCH(step)                                                                                                 \
    do {                                                                                                               \
        ip += (step);                                                                                                  \
        w = *ip;                                                                                                       \
        [[clang::musttail]] return kHandlers[w & 0xFF](ARGUMENTS);                                                     \
    } while (false)
#define NEXT DISPATCH(1)
#define NEXT_AFTER_SLOT DISPATCH(2)
#define HANDLER(name) FASTARM_HANDLER_ABI void H_##name(PARAMETERS)
#define GO(name) [[clang::musttail]] return H_##name(ARGUMENTS)
#define LEAVE(reason)                                                                                                  \
    do {                                                                                                               \
        ctx->exit = (reason);                                                                                          \
        ctx->ip = ip;                                                                                                  \
        ctx->budget = budget;                                                                                          \
        ctx->nzcv = PackFlags(ctx->nzcv, n, z, c, v);                                                                  \
        return;                                                                                                        \
    } while (false)

#include "kernel_cpp.inc"

void RunTail(Context* ctx) {
    std::uint64_t* const ip = ctx->ip + 1;
    std::uint32_t n = 0;
    std::uint32_t z = 0;
    std::uint32_t c = 0;
    std::uint32_t v = 0;
    UnpackFlags(ctx->nzcv, n, z, c, v);
    kHandlers[*ip & 0xFF](ctx, ip, *ip, ctx->budget, n, z, c, v);
}

}  // namespace

const Kernel& TailCallKernel() noexcept {
    static constexpr Kernel kKernel{false, Encode, nullptr, RunTail};
    return kKernel;
}

}  // namespace fastarm

#else

namespace fastarm {

const Kernel& TailCallKernel() noexcept {
    return GotoKernel();
}

}  // namespace fastarm

#endif
