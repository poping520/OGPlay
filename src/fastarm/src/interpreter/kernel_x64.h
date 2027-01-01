#pragma once

#include "direct_memory.h"
#include "fastarm/address_space.h"
#include "hook_scope.h"
#include "neon.h"

#include <cstring>
#include <emmintrin.h>

namespace fastarm::cpp_kernel {

#if defined(_MSC_VER)
#define FASTARM_NOINLINE __declspec(noinline)
#else
#define FASTARM_NOINLINE [[gnu::noinline]]
#endif

inline constexpr unsigned kScalar = 1, kNeon = 2;

// Only the first switch saves the host. Both guest modes accumulate exceptions in the same MXCSR bits.
FASTARM_NOINLINE inline bool EnterFp(Context& ctx, unsigned requested) {
    const unsigned control = ctx.vfp.fpscr >> 22 & 7;  // FZ:RMode
    if (requested == kScalar && (control & 4)) return false;
    const auto csr = _mm_getcsr();
    if (!ctx.vfp_active) ctx.host_fpcr = csr;
    const unsigned mode = requested == kScalar ? control : 0;
    _mm_setcsr(0x1F80 | ((mode & 1) << 14) | ((mode & 2) << 12) | (ctx.vfp_active ? csr & 0x3F : 0));
    ctx.vfp_active = control == 0 ? kScalar | kNeon : requested;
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

template <bool load, class Unit>
void TransferUnits(std::uint8_t* file, std::uintptr_t host, unsigned size) {
    for (unsigned i = 0; i < size; i += sizeof(Unit)) {
        if constexpr (load) {
            const auto value = LoadAligned<Unit>(host + i);
            std::memcpy(file + i, &value, sizeof(value));
        } else {
            Unit value;
            std::memcpy(&value, file + i, sizeof(value));
            StoreAligned(host + i, value);
        }
    }
}

template <bool load>
FASTARM_NOINLINE bool TransferNeon(Context& ctx, unsigned d, unsigned rn, unsigned rm, unsigned imm) {
    const unsigned size = imm & 255, bytes = (imm >> 8) & 255;
    const auto address = ctx.regs[rn];
    if (address & (imm >> 16)) return false;
    if ((address & (AddressSpace::kPageSize - 1)) > AddressSpace::kPageSize - size) return false;
    const auto bias = (load ? ctx.read_table : ctx.write_table)[address >> AddressSpace::kPageBits];
    if (!bias) return false;

    // Match the reference transfer unit, including byte accesses for unaligned elements.
    auto* file = reinterpret_cast<std::uint8_t*>(ctx.vfp.regs.data() + d);
    if (bytes >= 4 && !(address & 3))
        TransferUnits<load, std::uint32_t>(file, bias + address, size);
    else if (bytes == 2 && !(address & 1))
        TransferUnits<load, std::uint16_t>(file, bias + address, size);
    else
        TransferUnits<load, std::uint8_t>(file, bias + address, size);
    if (rm != 15) ctx.regs[rn] = address + (rm == 13 ? size : ctx.regs[rm]);
    return true;
}

template <bool q>
__m128 LoadNeon(const std::uint32_t* file) {
    if constexpr (q) return _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(file)));
    // Repeat the D lanes even for vector-by-scalar operations (zero padding could multiply zero by infinity).
    const auto lo = _mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(file)));
    return _mm_movelh_ps(lo, lo);
}

inline __m128i TwiceMagnitude(__m128 x) {
    return _mm_slli_epi32(_mm_castps_si128(x), 1);
}

inline __m128i DenormalMask(__m128 x) {
    // Bias the unsigned interval 0 < 2*abs(bits) < 2*FLT_MIN to the top of the signed range.
    const auto bias = _mm_set1_epi32(0x7F000000);
    return _mm_cmpgt_epi32(_mm_add_epi32(TwiceMagnitude(x), bias), bias);
}

inline __m128i NanMask(__m128 x) {
    const auto magnitude = _mm_and_si128(_mm_castps_si128(x), _mm_set1_epi32(0x7FFFFFFF));
    return _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(0x7F800000));
}

template <bool product = false>
bool ReplayNeon(__m128 result, __m128 x = _mm_setzero_ps(), __m128 y = _mm_setzero_ps()) {
    // As in the x64 JIT, rotate NaNs and magnitudes <= FLT_MIN into one signed range.
    const auto magnitude = TwiceMagnitude(result);
    const auto suspect =
        _mm_cmpgt_epi32(_mm_add_epi32(magnitude, _mm_set1_epi32(0x7EFFFFFE)), _mm_set1_epi32(0x7DFFFFFE));
    if (!_mm_movemask_epi8(suspect)) return false;
    const auto zero = _mm_setzero_si128();
    auto valid = _mm_cmpeq_epi32(magnitude, zero);
    if constexpr (product) {
        const auto zero_factor =
            _mm_or_si128(_mm_cmpeq_epi32(TwiceMagnitude(x), zero), _mm_cmpeq_epi32(TwiceMagnitude(y), zero));
        valid = _mm_and_si128(valid, zero_factor);
    }
    return _mm_movemask_epi8(_mm_andnot_si128(valid, suspect)) != 0;
}

template <bool q, bool scalar>
FASTARM_NOINLINE bool NeonArithmetic(Context& ctx, unsigned d, unsigned n, unsigned m, NeonOp op) {
    using enum NeonOp;
    auto* file = ctx.vfp.regs.data();
    __m128 y;
    if constexpr (scalar)
        y = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(file[m])));
    else
        y = LoadNeon<q>(file + m);
    __m128 result;
    if (!scalar && (op == FAbs || op == FNeg)) {
        const auto sign = _mm_set1_ps(-0.0F);
        result = op == FAbs ? _mm_andnot_ps(sign, y) : _mm_xor_ps(sign, y);
    } else {
        if (!(ctx.vfp_active & kNeon)) EnterFp(ctx, kNeon);
        const auto x = LoadNeon<q>(file + n);
        if (_mm_movemask_epi8(_mm_or_si128(DenormalMask(x), DenormalMask(y)))) return false;
        if (!scalar && (op == FMin || op == FMax)) {
            // Compare bits before MINPS/MAXPS, which would signal invalid even for quiet NaNs.
            if (_mm_movemask_epi8(_mm_or_si128(NanMask(x), NanMask(y)))) return false;
            result = op == FMin ? _mm_or_ps(_mm_min_ps(x, y), _mm_min_ps(y, x))
                                : _mm_and_ps(_mm_max_ps(x, y), _mm_max_ps(y, x));
        } else if (!scalar && (op == FAdd || op == FSub)) {
            result = op == FAdd ? _mm_add_ps(x, y) : _mm_sub_ps(x, y);
            if (ReplayNeon(result)) return false;
        } else {
            const auto acc = op == FMul ? _mm_setzero_ps() : LoadNeon<q>(file + d);
            if (op != FMul && _mm_movemask_epi8(DenormalMask(acc))) return false;
            // A flushed product can set IXC on x86 alone. Undo the trial before replaying either stage.
            const auto saved = _mm_getcsr();
            const auto product = _mm_mul_ps(x, y);
            bool replay = ReplayNeon<true>(product, x, y);
            result = product;
            if (!replay && op != FMul) {
                result = op == FMla ? _mm_add_ps(acc, product) : _mm_sub_ps(acc, product);
                replay = ReplayNeon(result);
            }
            if (replay) {
                _mm_setcsr(saved);
                return false;
            }
        }
    }
    std::memcpy(file + d, &result, q ? 16 : 8);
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
