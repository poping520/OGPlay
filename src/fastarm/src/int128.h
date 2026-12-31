#pragma once

#include <compare>
#include <concepts>
#include <cstdint>
#include <type_traits>

namespace fastarm::detail {

#if defined(__SIZEOF_INT128__) && !defined(FASTARM_PORTABLE_INT128)
__extension__ using UInt128 = unsigned __int128;
__extension__ using Int128 = __int128;
#else

// Only the operations needed by VFP significands and NEON lanes. Arithmetic is
// modulo 2^128. Signedness affects ordering and right shift of the upper half.
template <bool Signed>
class Integer128 {
    using U64 = std::uint64_t;
    using High = std::conditional_t<Signed, std::int64_t, U64>;
    U64 hi, lo;

    Integer128(U64 high, U64 low) : hi(high), lo(low) {}

public:
    template <std::integral T>
    Integer128(T value) : hi(0), lo(static_cast<U64>(value)) {
        if constexpr (std::is_signed_v<T>) hi = static_cast<U64>(value < 0 ? -1 : 0);
    }

    explicit operator bool() const { return hi || lo; }

    explicit operator U64() const { return lo; }

    explicit operator std::uint32_t() const { return static_cast<std::uint32_t>(lo); }

    explicit operator std::int8_t() const { return static_cast<std::int8_t>(lo); }

    bool operator==(const Integer128&) const = default;

    friend auto operator<=>(Integer128 a, Integer128 b) {
        if (a.hi != b.hi) return High(a.hi) <=> High(b.hi);
        return a.lo <=> b.lo;
    }

    friend Integer128 operator+(Integer128 a, Integer128 b) {
        const U64 low = a.lo + b.lo;
        return {a.hi + b.hi + (low < a.lo), low};
    }

    friend Integer128 operator-(Integer128 a, Integer128 b) { return {a.hi - b.hi - (a.lo < b.lo), a.lo - b.lo}; }

    Integer128 operator-() const { return 0 - *this; }

    friend Integer128 operator*(Integer128 a, Integer128 b) {
        // Split the low product into four 32 x 32 products to retain its carry.
        const U64 al = std::uint32_t(a.lo), ah = a.lo >> 32;
        const U64 bl = std::uint32_t(b.lo), bh = b.lo >> 32;
        const U64 middle = (al * bl >> 32) + std::uint32_t(ah * bl) + std::uint32_t(al * bh);
        const U64 carry = ah * bh + (ah * bl >> 32) + (al * bh >> 32) + (middle >> 32);
        return {carry + a.hi * b.lo + a.lo * b.hi, a.lo * b.lo};
    }

    friend Integer128 operator/(Integer128 a, U64 divisor)
        requires(!Signed)
    {
        // VFP can produce a 65-bit quotient. Divide the high limb first, then
        // bring down each low bit, preserving the carry out of the remainder.
        U64 remainder = a.hi % divisor;
        U64 low = 0;
        for (int i = 63; i >= 0; --i) {
            const bool carry = (remainder >> 63) != 0;
            remainder = (remainder << 1) | ((a.lo >> i) & 1);
            if (carry || remainder >= divisor) {
                remainder -= divisor;
                low |= U64{1} << i;
            }
        }
        return {a.hi / divisor, low};
    }

    Integer128 operator<<(unsigned n) const {
        if (!n) return *this;
        if (n >= 64) return {lo << (n - 64), 0};
        return {(hi << n) | (lo >> (64 - n)), lo << n};
    }

    Integer128 operator>>(unsigned n) const {
        if (!n) return *this;
        if (n >= 64) return {Signed ? U64(High(hi) >> 63) : 0, U64(High(hi) >> (n - 64))};
        return {U64(High(hi) >> n), (lo >> n) | (hi << (64 - n))};
    }

    Integer128& operator<<=(unsigned n) { return *this = *this << n; }

    Integer128 operator~() const { return {~hi, ~lo}; }

    Integer128 operator&(Integer128 b) const { return {hi & b.hi, lo & b.lo}; }

    Integer128 operator|(Integer128 b) const { return {hi | b.hi, lo | b.lo}; }

    Integer128 operator^(Integer128 b) const { return {hi ^ b.hi, lo ^ b.lo}; }

    Integer128& operator^=(Integer128 b) { return *this = *this ^ b; }
};

using UInt128 = Integer128<false>;
using Int128 = Integer128<true>;
#endif

}  // namespace fastarm::detail
