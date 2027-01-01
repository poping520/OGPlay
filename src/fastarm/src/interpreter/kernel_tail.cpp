#include "kernel_cpp.h"

#if __has_cpp_attribute(clang::musttail)
// Handlers share one signature and rarely use all of it.
#pragma clang diagnostic ignored "-Wunused-parameter"

// Tail-call dispatch: one function per handler, hot state in argument registers, guest registers in Context.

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
#define DECLARE(index) FASTARM_HANDLER_ABI void H_BCC_##index(PARAMETERS);
FASTARM_CONDITIONS(DECLARE)
#undef DECLARE
#define FASTARM_CPP_OP(name) FASTARM_HANDLER_ABI void H_##name(PARAMETERS);
#include "cpp_ops.def"
#undef FASTARM_CPP_OP

constexpr Handler kHandlers[] = {
#define FASTARM_OP(name, arity) H_##name,
#include "micro_ops.def"
#undef FASTARM_OP
#define ENTRY(index) H_BCC_##index,
    FASTARM_CONDITIONS(ENTRY)
#undef ENTRY
#define FASTARM_CPP_OP(name) H_##name,
#include "cpp_ops.def"
#undef FASTARM_CPP_OP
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
