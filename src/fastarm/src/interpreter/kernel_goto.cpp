#include "kernel_cpp.h"

#if defined(FASTARM_SWITCH_DISPATCH) || (!defined(__GNUC__) && !defined(__clang__))
#define FASTARM_USE_SWITCH 1
#else
#define FASTARM_USE_SWITCH 0
#endif

// Encode only produces ids with a handler, so the single dispatch of the switch needs no range check.
#if defined(_MSC_VER) && !defined(__clang__)
#define FASTARM_UNREACHABLE __assume(false)
#else
#define FASTARM_UNREACHABLE __builtin_unreachable()
#endif

// Both dispatchers use the same op numbers, labels and handler bodies.
namespace fastarm {
namespace {

using namespace cpp_kernel;

void RunGoto(Context* ctx) {
#if !FASTARM_USE_SWITCH
    static const void* const kHandlers[] = {
#define FASTARM_OP(name, arity) &&L_##name,
#include "micro_ops.def"
#undef FASTARM_OP
#define ENTRY(index) &&L_BCC_##index,
        FASTARM_CONDITIONS(ENTRY)
#undef ENTRY
#define FASTARM_CPP_OP(name) &&L_##name,
#include "cpp_ops.def"
#undef FASTARM_CPP_OP
    };
#endif
    std::uint64_t* ip = ctx->ip;
    std::uint64_t w = 0;
    std::int64_t budget = ctx->budget;
    std::uint32_t n = 0;
    std::uint32_t z = 0;
    std::uint32_t c = 0;
    std::uint32_t v = 0;
    UnpackFlags(ctx->nzcv, n, z, c, v);

#if FASTARM_USE_SWITCH
#define DISPATCH(step)                                                                                                 \
    do {                                                                                                               \
        ip += (step);                                                                                                  \
        goto dispatch;                                                                                                 \
    } while (false)
#else
#define DISPATCH(step)                                                                                                 \
    do {                                                                                                               \
        ip += (step);                                                                                                  \
        w = *ip;                                                                                                       \
        goto* kHandlers[w & 0xFF];                                                                                     \
    } while (false)
#endif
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
#if FASTARM_USE_SWITCH
dispatch:
    w = *ip;
    switch (w & 0xFF) {
#define FASTARM_OP(name, arity)                                                                                        \
    case static_cast<unsigned>(OpId::name): GO(name);
#include "micro_ops.def"
#undef FASTARM_OP
#define BCC_CASE(i)                                                                                                    \
    case kPortableOps + i: GO(BCC_##i);
        FASTARM_CONDITIONS(BCC_CASE)
#undef BCC_CASE
#define FASTARM_CPP_OP(name)                                                                                           \
    case DispatchId(OpId::name): GO(name);
#include "cpp_ops.def"
#undef FASTARM_CPP_OP
    default: FASTARM_UNREACHABLE;
    }
#endif
#include "kernel_cpp.inc"
}

}  // namespace

const Kernel& GotoKernel() noexcept {
    static constexpr Kernel kKernel{false, Encode, nullptr, RunGoto};
    return kKernel;
}

}  // namespace fastarm
