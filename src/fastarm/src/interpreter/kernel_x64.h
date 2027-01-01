#pragma once

#include "direct_memory.h"
#include "fastarm/address_space.h"
#include "hook_scope.h"

#include <cstring>
#include <emmintrin.h>

namespace fastarm::cpp_kernel {

#if defined(_MSC_VER)
#define FASTARM_NOINLINE __declspec(noinline)
#else
#define FASTARM_NOINLINE [[gnu::noinline]]
#endif

// Same scalar mode as HookScope::EnterGuest. Only the first operation after a return to the host pays for the switch.
FASTARM_NOINLINE inline bool EnterScalar(Context& ctx) {
    if (ctx.vfp.fpscr & (1U << 24)) return false;
    ctx.host_fpcr = _mm_getcsr();
    const unsigned mode = ctx.vfp.fpscr >> 22 & 3;
    _mm_setcsr(0x1F80 | ((mode & 1) << 14) | ((mode & 2) << 12));
    ctx.vfp_active = mode == 0 ? 3 : 1;
    return true;
}

inline std::uint32_t ReadFpscr(const Context& ctx) {
    // MXCSR.DE has no counterpart with guest FZ disabled.
    const auto csr = ctx.vfp_active ? _mm_getcsr() : 0U;
    return ctx.vfp.fpscr | ctx.fpscr_nzcv | (csr & 1) | ((csr >> 1) & 0x1E);
}

FASTARM_NOINLINE inline void WriteFpscr(Context& ctx, std::uint32_t value) {
    // The write replaces accumulated flags. Re-enter lazily, using the new rounding and FZ bits.
    if (ctx.vfp_active) {
        _mm_setcsr(static_cast<unsigned>(ctx.host_fpcr));
        ctx.vfp_active = 0;
    }
    ctx.vfp.fpscr = value;
    HookScope::Split(ctx);
}

FASTARM_NOINLINE inline bool LoadExclusive(Context& ctx, std::uint32_t address, std::uint32_t& dst) {
    const auto bias = ctx.read_table[address >> AddressSpace::kPageBits];
    if (!bias || (address & 3)) return false;
    auto& r = ctx.exclusive;
    auto& slot = r.versions[(address >> 3) & ((1U << FA_MONITOR_BITS) - 1)];
    const auto version = slot.load(std::memory_order_acquire);
    const auto value = LoadAligned<std::uint32_t>(bias + address);
    r.address = GuestAddress{address};
    r.version = version;
    r.size = (version & 1) ? 0 : 4;
    r.value = value;
    dst = value;
    return true;
}

FASTARM_NOINLINE inline bool StoreExclusive(Context& ctx, std::uint32_t address, std::uint32_t value,
                                            std::uint32_t& status) {
    if (address & 3) return false;
    auto& r = ctx.exclusive;
    bool stored = false;
    if (r.size == 4 && r.address == GuestAddress{address}) {
        const auto page = address >> AddressSpace::kPageBits;
        const auto bias = ctx.write_table[page];
        // Leave the reservation intact if the reference interpreter must call the host.
        if (!bias || bias != ctx.read_table[page]) return false;
        auto& slot = r.versions[(address >> 3) & ((1U << FA_MONITOR_BITS) - 1)];
        auto before = r.version;
        if (slot.compare_exchange_strong(before, r.version + 1, std::memory_order_acq_rel)) {
            auto expected = static_cast<std::uint32_t>(r.value);
            stored = DirectAtomic<std::uint32_t>(bias + address).compare_exchange_strong(expected, value);
            slot.store(before + 2, std::memory_order_release);
        }
    }
    r.size = 0;
    status = !stored;
    return true;
}

#undef FASTARM_NOINLINE

// Keep the register file in its integer representation, including unaligned pairs of words.
struct Single {
    using Bits = std::uint32_t;
    static constexpr Bits kSign = 0x80000000;
    static constexpr Bits kInfinity = 0x7F800000;
    static constexpr Bits kMinimum = 0x00800000;

    static Bits Read(const std::uint32_t* p) { return *p; }

    static void Write(std::uint32_t* p, Bits bits) { *p = bits; }

    static __m128 Load(const std::uint32_t* p) { return _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(*p))); }

    static Bits Raw(__m128 x) { return static_cast<Bits>(_mm_cvtsi128_si32(_mm_castps_si128(x))); }

    static __m128 Add(__m128 x, __m128 y) { return _mm_add_ss(x, y); }

    static __m128 Sub(__m128 x, __m128 y) { return _mm_sub_ss(x, y); }

    static __m128 Mul(__m128 x, __m128 y) { return _mm_mul_ss(x, y); }

    static __m128 Div(__m128 x, __m128 y) { return _mm_div_ss(x, y); }

    static __m128 Sqrt(__m128 x) { return _mm_sqrt_ss(x); }

    static __m128 Neg(__m128 x) { return _mm_xor_ps(x, _mm_set_ss(-0.0F)); }

    static __m128 FromSigned(int x) { return _mm_cvtsi32_ss(_mm_setzero_ps(), x); }

    static __m128 FromUnsigned(std::uint32_t x) { return _mm_cvtsi64_ss(_mm_setzero_ps(), x); }

    static int ToSigned(__m128 x) { return _mm_cvttss_si32(x); }

    static std::uint32_t ToUnsigned(__m128 x) { return static_cast<std::uint32_t>(_mm_cvttss_si64(x)); }

    static bool InRange(__m128 x) {
        return _mm_comigt_ss(x, _mm_set_ss(-1.0F)) && _mm_comilt_ss(x, _mm_set_ss(0x1p32F));
    }

    static bool Unordered(__m128 x, __m128 y) { return (_mm_movemask_ps(_mm_cmpunord_ss(x, y)) & 1) != 0; }

    static bool Equal(__m128 x, __m128 y) { return _mm_ucomieq_ss(x, y) != 0; }

    static bool Less(__m128 x, __m128 y) { return _mm_ucomilt_ss(x, y) != 0; }
};

struct Double {
    using Bits = std::uint64_t;
    static constexpr Bits kSign = 0x8000000000000000;
    static constexpr Bits kInfinity = 0x7FF0000000000000;
    static constexpr Bits kMinimum = 0x0010000000000000;

    static Bits Read(const std::uint32_t* p) {
        Bits bits;
        std::memcpy(&bits, p, sizeof(bits));
        return bits;
    }

    static void Write(std::uint32_t* p, Bits bits) { std::memcpy(p, &bits, sizeof(bits)); }

    static __m128d Load(const std::uint32_t* p) {
        return _mm_castsi128_pd(_mm_cvtsi64_si128(static_cast<std::int64_t>(Read(p))));
    }

    static Bits Raw(__m128d x) { return static_cast<Bits>(_mm_cvtsi128_si64(_mm_castpd_si128(x))); }

    static __m128d Add(__m128d x, __m128d y) { return _mm_add_sd(x, y); }

    static __m128d Sub(__m128d x, __m128d y) { return _mm_sub_sd(x, y); }

    static __m128d Mul(__m128d x, __m128d y) { return _mm_mul_sd(x, y); }

    static __m128d Div(__m128d x, __m128d y) { return _mm_div_sd(x, y); }

    static __m128d Sqrt(__m128d x) { return _mm_sqrt_sd(x, x); }

    static __m128d Neg(__m128d x) { return _mm_xor_pd(x, _mm_set_sd(-0.0)); }

    static __m128d FromSigned(int x) { return _mm_cvtsi32_sd(_mm_setzero_pd(), x); }

    static __m128d FromUnsigned(std::uint32_t x) { return _mm_cvtsi64_sd(_mm_setzero_pd(), x); }

    static int ToSigned(__m128d x) { return _mm_cvttsd_si32(x); }

    static std::uint32_t ToUnsigned(__m128d x) { return static_cast<std::uint32_t>(_mm_cvttsd_si64(x)); }

    static bool InRange(__m128d x) {
        return _mm_comigt_sd(x, _mm_set_sd(-1.0)) && _mm_comilt_sd(x, _mm_set_sd(0x1p32));
    }

    static bool Unordered(__m128d x, __m128d y) { return (_mm_movemask_pd(_mm_cmpunord_sd(x, y)) & 1) != 0; }

    static bool Equal(__m128d x, __m128d y) { return _mm_ucomieq_sd(x, y) != 0; }

    static bool Less(__m128d x, __m128d y) { return _mm_ucomilt_sd(x, y) != 0; }
};

template <class F>
bool IsNan(typename F::Bits bits) {
    return (bits & ~F::kSign) > F::kInfinity;
}

// ARM tests tininess before rounding. Replay a result rounded to the smallest normal, including a partial product.
template <class F>
bool ReplayRounded(typename F::Bits bits) {
    return IsNan<F>(bits) || (bits & ~F::kSign) == F::kMinimum;
}

}  // namespace fastarm::cpp_kernel
