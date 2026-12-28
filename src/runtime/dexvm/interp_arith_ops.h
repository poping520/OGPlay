#pragma once
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <cstdint>

namespace ogplay::runtime::dexvm {
namespace {

[[nodiscard]] inline float AsFloat(const std::uint32_t bits) {
    float value{};
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

[[nodiscard]] inline std::uint32_t FloatBits(const float value) {
    std::uint32_t bits{};
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

[[nodiscard]] inline double AsDouble(const std::uint64_t bits) {
    double value{};
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

[[nodiscard]] inline std::uint64_t DoubleBits(const double value) {
    std::uint64_t bits{};
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

template <typename Integral, typename Float>
[[nodiscard]] inline Integral SaturateToInt(const Float value) {
    // Dalvik float->int conversion: NaN -> 0, out of range -> clamp
    // (OP_FLOAT_TO_INT.cpp / OP_DOUBLE_TO_LONG.cpp).
    if (std::isnan(value)) return 0;
    constexpr auto minimum = std::numeric_limits<Integral>::min();
    constexpr auto maximum = std::numeric_limits<Integral>::max();
    if (value >= static_cast<Float>(maximum)) return maximum;
    if (value <= static_cast<Float>(minimum)) return minimum;
    return static_cast<Integral>(value);
}

template <typename Value>
struct BinopResult final {
    bool handled{};
    bool has_value{};
    Value value{};
};

template <typename Signed>
[[nodiscard]] inline BinopResult<Signed> IntegralBinop(const Signed lhs, const Signed rhs,
                                                       const std::uint8_t operation) {
    using Unsigned = std::make_unsigned_t<Signed>;
    Signed result{};
    switch (operation) {
    case 0: result = static_cast<Signed>(static_cast<Unsigned>(lhs) + static_cast<Unsigned>(rhs)); break;
    case 1: result = static_cast<Signed>(static_cast<Unsigned>(lhs) - static_cast<Unsigned>(rhs)); break;
    case 2: result = static_cast<Signed>(static_cast<Unsigned>(lhs) * static_cast<Unsigned>(rhs)); break;
    case 3:
        if (rhs == 0) return {true, false, {}};
        result = lhs == std::numeric_limits<Signed>::min() && rhs == -1 ? lhs : static_cast<Signed>(lhs / rhs);
        break;
    case 4:
        if (rhs == 0) return {true, false, {}};
        result = lhs == std::numeric_limits<Signed>::min() && rhs == -1 ? 0 : static_cast<Signed>(lhs % rhs);
        break;
    case 5: result = static_cast<Signed>(lhs & rhs); break;
    case 6: result = static_cast<Signed>(lhs | rhs); break;
    case 7: result = static_cast<Signed>(lhs ^ rhs); break;
    case 8:
        result = static_cast<Signed>(static_cast<Unsigned>(lhs)
                                     << (static_cast<Unsigned>(rhs) & (sizeof(Signed) * 8U - 1U)));
        break;
    case 9: result = static_cast<Signed>(lhs >> (static_cast<Unsigned>(rhs) & (sizeof(Signed) * 8U - 1U))); break;
    case 10:
        result = static_cast<Signed>(static_cast<Unsigned>(lhs) >>
                                     (static_cast<Unsigned>(rhs) & (sizeof(Signed) * 8U - 1U)));
        break;
    default: return {};
    }
    return {true, true, result};
}

template <typename Float>
[[nodiscard]] inline BinopResult<Float> FloatingBinop(const Float lhs, const Float rhs, const std::uint8_t operation) {
    switch (operation) {
    case 0: return {true, true, static_cast<Float>(lhs + rhs)};
    case 1: return {true, true, static_cast<Float>(lhs - rhs)};
    case 2: return {true, true, static_cast<Float>(lhs * rhs)};
    case 3: return {true, true, static_cast<Float>(lhs / rhs)};
    case 4: return {true, true, std::fmod(lhs, rhs)};
    default: return {};
    }
}

}  // namespace

}  // namespace ogplay::runtime::dexvm
