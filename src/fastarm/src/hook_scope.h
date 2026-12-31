#pragma once

#include "context.h"
#include "vfp.h"

#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace fastarm {

// Around every call of a Host hook: FPSCR is complete, and the floating-point environment is the embedder's again if the
// assembly kernel had set up the guest's. After an access to memory that of the guest returns, because the rest of the
// trace relies on it. After an SVC the kernel sets it up when the next instruction needs it.
class HookScope {
public:
    enum class After : std::uint8_t { Guest, Host };

    HookScope(Context& context, After after)
        : context_(context), guest_after_(after == After::Guest && context.vfp_active != 0) {
        RestoreHost(context_);
        if (context_.fpscr_nzcv != 0) context_.vfp.fpscr |= context_.fpscr_nzcv;
    }

    ~HookScope() {
        if ((context_.vfp.fpscr | context_.fpscr_nzcv) != 0) Split(context_);
        if (guest_after_) EnterGuest(context_);
    }

    HookScope(const HookScope&) = delete;
    HookScope& operator=(const HookScope&) = delete;

    // Inside of the library the condition flags of FPSCR are apart from the rest.
    static void Split(Context& context) {
        context.fpscr_nzcv = context.vfp.fpscr & 0xF0000000;
        context.vfp.fpscr &= kFpscrMask & 0x0FFFFFFF;
    }

    // What fa_vfp_leave does in the kernel. The registers are only written if that makes a difference, because it is slow.
    static void RestoreHost([[maybe_unused]] Context& context) {
#if FASTARM_HAS_ARM64_KERNEL
        if (context.vfp_active == 0) return;
        context.vfp_active = 0;
        std::uint64_t value = 0;
        __asm__ volatile("mrs %0, fpsr" : "=r"(value));
        context.vfp.fpscr |= static_cast<std::uint32_t>(value) & kFpscrFlags;
        if (value != context.host_fpsr) __asm__ volatile("msr fpsr, %0" : : "r"(context.host_fpsr));
        __asm__ volatile("mrs %0, fpcr" : "=r"(value));
        if (value != context.host_fpcr) __asm__ volatile("msr fpcr, %0" : : "r"(context.host_fpcr));
#elif defined(_M_X64) || defined(__x86_64__)
        if (!context.vfp_active) return;
        context.vfp_active = 0;
        const auto csr = _mm_getcsr();
        context.vfp.fpscr |= (csr & 1) | ((csr >> 1) & 0x1E);  // discard DE
        _mm_setcsr(static_cast<unsigned>(context.host_fpcr));
#endif
    }

private:
    // What fa_vfp_start does in the kernel.
    static void EnterGuest([[maybe_unused]] Context& context) {
#if FASTARM_HAS_ARM64_KERNEL
        std::uint64_t value = 0;
        __asm__ volatile("mrs %0, fpcr" : "=r"(context.host_fpcr));
        __asm__ volatile("mrs %0, fpsr" : "=r"(context.host_fpsr));
        value = context.vfp.fpscr & kFpscrControl;
        context.vfp_active = (value & kFpscrRounding) == 0 ? FA_NEON_VISITS + 1 : 1;
        if (value != context.host_fpcr) __asm__ volatile("msr fpcr, %0" : : "r"(value));
        if ((context.host_fpsr & ~std::uint64_t{context.vfp.fpscr}) != 0) __asm__ volatile("msr fpsr, xzr");
#elif defined(_M_X64) || defined(__x86_64__)
        if (context.vfp.fpscr & (1U << 24)) return;  // the hook enabled FZ
        context.host_fpcr = _mm_getcsr();
        const unsigned mode = context.vfp.fpscr >> 22 & 3;
        _mm_setcsr(0x1F80 | ((mode & 1) << 14) | ((mode & 2) << 12));
        context.vfp_active = mode == 0 ? 3 : 1;
#endif
    }

    Context& context_;
    const bool guest_after_;
};

}  // namespace fastarm
