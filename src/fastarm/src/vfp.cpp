#include "vfp.h"

#include "decode.h"
#include "int128.h"
#include "neon.h"

#include <bit>

namespace fastarm {
namespace {

using Wide = detail::UInt128;

enum Exception : std::uint32_t {
    kInvalid = 1U << 0,
    kDivideByZero = 1U << 1,
    kOverflow = 1U << 2,
    kUnderflow = 1U << 3,
    kInexact = 1U << 4,
    kInputDenormal = 1U << 7,
};

enum class Rounding : std::uint8_t { Nearest, Up, Down, Zero };

struct Format {
    int exponent_bits;
    int fraction_bits;

    [[nodiscard]] constexpr int Bits() const { return 1 + exponent_bits + fraction_bits; }

    [[nodiscard]] constexpr int MinExponent() const { return 2 - (1 << (exponent_bits - 1)); }

    [[nodiscard]] constexpr std::uint64_t MaxBiased() const { return (std::uint64_t{1} << exponent_bits) - 1; }

    [[nodiscard]] constexpr std::uint64_t Sign(bool sign) const { return std::uint64_t{sign} << (Bits() - 1); }

    [[nodiscard]] constexpr std::uint64_t Infinity(bool sign) const {
        return Sign(sign) | MaxBiased() << fraction_bits;
    }

    [[nodiscard]] constexpr std::uint64_t Quiet() const { return std::uint64_t{1} << (fraction_bits - 1); }

    [[nodiscard]] constexpr std::uint64_t DefaultNan() const { return Infinity(false) | Quiet(); }

    [[nodiscard]] constexpr std::uint64_t Fraction(std::uint64_t value) const {
        return value & ((std::uint64_t{1} << fraction_bits) - 1);
    }
};

constexpr Format kHalf{5, 10};
constexpr Format kSingle{8, 23};
constexpr Format kDouble{11, 52};

enum class Kind : std::uint8_t { Zero, Finite, Infinity, QuietNan, SignallingNan };

// A finite value is mantissa * 2^(exponent - 63); bit 63 of the mantissa is set.
struct Number {
    Kind kind = Kind::Zero;
    bool sign = false;
    int exponent = 0;
    std::uint64_t mantissa = 0;

    [[nodiscard]] bool IsNan() const { return kind >= Kind::QuietNan; }
};

// Follows the pseudocode of the ARMv7-A manual. Operands and results are bit patterns.
class Calculator {
public:
    explicit Calculator(std::uint32_t fpscr) : fpscr_(fpscr) {}

    [[nodiscard]] std::uint32_t Exceptions() const { return exceptions_; }

    std::uint64_t Add(std::uint64_t a, std::uint64_t b, Format f, bool subtract = false) {
        const Number x = Unpack(a, f);
        Number y = Unpack(b, f);
        if (std::uint64_t nan = 0; Nans(a, x, b, y, f, nan)) return nan;
        if (subtract) y.sign = !y.sign;
        if (x.kind == Kind::Infinity && y.kind == Kind::Infinity && x.sign != y.sign) return Invalid(f);
        if (x.kind == Kind::Infinity) return f.Infinity(x.sign);
        if (y.kind == Kind::Infinity) return f.Infinity(y.sign);
        if (x.kind == Kind::Zero && y.kind == Kind::Zero) {
            return f.Sign(x.sign == y.sign ? x.sign : Mode() == Rounding::Down);
        }
        if (x.kind == Kind::Zero) return Round(y.sign, y.mantissa, y.exponent - 63, f, Mode());
        if (y.kind == Kind::Zero) return Round(x.sign, x.mantissa, x.exponent - 63, f, Mode());
        const bool swap = x.exponent < y.exponent || (x.exponent == y.exponent && x.mantissa < y.mantissa);
        const Number& large = swap ? y : x;
        const Number& small = swap ? x : y;
        const Wide left = Wide{large.mantissa} << 62;
        const Wide right = ShiftRight(Wide{small.mantissa} << 62, large.exponent - small.exponent);
        const Wide sum = large.sign == small.sign ? left + right : left - right;
        if (sum == 0) return f.Sign(Mode() == Rounding::Down);
        return Round(large.sign, sum, large.exponent - 125, f, Mode());
    }

    std::uint64_t Multiply(std::uint64_t a, std::uint64_t b, Format f) {
        const Number x = Unpack(a, f);
        const Number y = Unpack(b, f);
        if (std::uint64_t nan = 0; Nans(a, x, b, y, f, nan)) return nan;
        const bool sign = x.sign != y.sign;
        if (x.kind == Kind::Infinity || y.kind == Kind::Infinity) {
            return x.kind == Kind::Zero || y.kind == Kind::Zero ? Invalid(f) : f.Infinity(sign);
        }
        if (x.kind == Kind::Zero || y.kind == Kind::Zero) return f.Sign(sign);
        return Round(sign, Wide{x.mantissa} * y.mantissa, x.exponent + y.exponent - 126, f, Mode());
    }

    std::uint64_t Divide(std::uint64_t a, std::uint64_t b, Format f) {
        const Number x = Unpack(a, f);
        const Number y = Unpack(b, f);
        if (std::uint64_t nan = 0; Nans(a, x, b, y, f, nan)) return nan;
        const bool sign = x.sign != y.sign;
        if (x.kind == y.kind && x.kind != Kind::Finite) return Invalid(f);
        if (x.kind == Kind::Infinity) return f.Infinity(sign);
        if (y.kind == Kind::Zero) {
            exceptions_ |= kDivideByZero;
            return f.Infinity(sign);
        }
        if (x.kind == Kind::Zero || y.kind == Kind::Infinity) return f.Sign(sign);
        const Wide dividend = Wide{x.mantissa} << 64;
        const Wide quotient = dividend / y.mantissa;
        const bool rest = quotient * y.mantissa != dividend;
        return Round(sign, quotient << 1 | (rest ? 1 : 0), x.exponent - y.exponent - 65, f, Mode());
    }

    std::uint64_t SquareRoot(std::uint64_t a, Format f) {
        const Number x = Unpack(a, f);
        if (x.IsNan()) return Nan(a, x, f);
        if (x.kind == Kind::Zero) return f.Sign(x.sign);
        if (x.sign) return Invalid(f);
        if (x.kind == Kind::Infinity) return a;
        const int shift = ((x.exponent - 63) & 1) == 0 ? 62 : 63;  // leaves an even exponent
        const Wide square = Wide{x.mantissa} << shift;
        std::uint64_t root = 0;
        for (int bit = 63; bit >= 0; --bit) {
            const std::uint64_t next = root | std::uint64_t{1} << bit;
            if (Wide{next} * next <= square) root = next;
        }
        const bool rest = Wide{root} * root != square;
        return Round(false, Wide{root} << 1 | (rest ? 1 : 0), (x.exponent - 63 - shift) / 2 - 1, f, Mode());
    }

    // NZCV
    std::uint32_t Compare(std::uint64_t a, std::uint64_t b, Format f, bool signalling) {
        const Number x = Unpack(a, f);
        const Number y = Unpack(b, f);
        if (x.IsNan() || y.IsNan()) {
            if (signalling || x.kind == Kind::SignallingNan || y.kind == Kind::SignallingNan) exceptions_ |= kInvalid;
            return 3U << 28;
        }
        const int order = Order(x, y);
        return order == 0 ? 6U << 28 : order < 0 ? 8U << 28 : 2U << 28;
    }

    std::uint64_t Convert(std::uint64_t a, Format from, Format to) {
        const Number x = Unpack(a, from);
        const bool alternative = to.exponent_bits == 5 && Bit(fpscr_, 26);
        if (x.IsNan()) {
            if (x.kind == Kind::SignallingNan || alternative) exceptions_ |= kInvalid;
            if (alternative) return to.Sign(x.sign);
            if (Bit(fpscr_, 25)) return to.DefaultNan();
            const int narrower = from.fraction_bits - to.fraction_bits;
            const std::uint64_t fraction = from.Fraction(a);
            return to.Infinity(x.sign) | to.Quiet() | (narrower > 0 ? fraction >> narrower : fraction << -narrower);
        }
        if (x.kind == Kind::Infinity) {
            if (!alternative) return to.Infinity(x.sign);
            exceptions_ |= kInvalid;
            return to.Sign(x.sign) | 0x7FFF;
        }
        if (x.kind == Kind::Zero) return to.Sign(x.sign);
        return Round(x.sign, x.mantissa, x.exponent - 63, to, Mode());
    }

    std::uint32_t ToFixed(std::uint64_t a, Format f, int fraction, int width, bool is_signed, Rounding rounding) {
        const Number x = Unpack(a, f);
        if (x.IsNan()) exceptions_ |= kInvalid;
        if (x.IsNan() || x.kind == Kind::Zero) return 0;
        const int exponent = x.exponent + fraction;
        std::uint64_t integer = 0;
        std::uint64_t rest = 0;  // bit 63 is one half, with a sticky bit
        if (x.kind == Kind::Infinity || exponent >= 63) {
            integer = ~std::uint64_t{0} >> 1;
        } else {
            const Wide value = ShiftRight(Wide{x.mantissa} << 64, 63 - exponent);
            integer = static_cast<std::uint64_t>(value >> 64);
            rest = static_cast<std::uint64_t>(value);
        }
        if (RoundsUp(x.sign, (integer & 1) != 0, rest, rounding)) ++integer;
        const std::uint64_t limit = is_signed ? std::uint64_t{1} << (width - 1) : (std::uint64_t{1} << width) - 1;
        const std::uint64_t max = x.sign ? (is_signed ? limit : 0) : (is_signed ? limit - 1 : limit);
        if (integer > max) {
            exceptions_ |= kInvalid;
            integer = max;
        } else if (rest != 0) {
            exceptions_ |= kInexact;
        }
        return static_cast<std::uint32_t>(x.sign ? 0 - integer : integer);
    }

    std::uint64_t FromFixed(std::int64_t value, int fraction, Format f, Rounding rounding) {
        if (value == 0) return 0;
        const std::uint64_t magnitude =
            value < 0 ? 0 - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
        return Round(value < 0, magnitude, -fraction, f, rounding);
    }

    [[nodiscard]] Rounding Mode() const { return static_cast<Rounding>(Bits(fpscr_, 23, 22)); }

private:
    static Wide ShiftRight(Wide value, int amount) {
        if (amount == 0) return value;
        if (amount > 127) return value != 0 ? 1 : 0;
        return value >> amount | ((value << (128 - amount)) != 0 ? 1 : 0);
    }

    static int Order(const Number& x, const Number& y) {
        const bool zero_x = x.kind == Kind::Zero;
        const bool zero_y = y.kind == Kind::Zero;
        if (zero_x && zero_y) return 0;
        if (zero_x) return y.sign ? 1 : -1;
        if (zero_y || x.sign != y.sign) return x.sign ? -1 : 1;
        int magnitude = 0;
        if (x.kind != y.kind) {
            magnitude = x.kind == Kind::Infinity ? 1 : -1;
        } else if (x.kind == Kind::Finite) {
            magnitude = x.exponent != y.exponent   ? (x.exponent > y.exponent ? 1 : -1)
                        : x.mantissa != y.mantissa ? (x.mantissa > y.mantissa ? 1 : -1)
                                                   : 0;
        }
        return x.sign ? -magnitude : magnitude;
    }

    Number Unpack(std::uint64_t value, Format f) {
        Number number;
        number.sign = (value >> (f.Bits() - 1) & 1) != 0;
        const std::uint64_t biased = value >> f.fraction_bits & f.MaxBiased();
        const std::uint64_t fraction = f.Fraction(value);
        const bool half = f.exponent_bits == 5;
        if (biased == 0) {
            if (fraction == 0) return number;
            if (!half && Bit(fpscr_, 24)) {
                exceptions_ |= kInputDenormal;
                return number;
            }
            const int shift = std::countl_zero(fraction);
            number.kind = Kind::Finite;
            number.mantissa = fraction << shift;
            number.exponent = f.MinExponent() - f.fraction_bits + 63 - shift;
        } else if (biased == f.MaxBiased() && !(half && Bit(fpscr_, 26))) {
            number.kind = fraction == 0                 ? Kind::Infinity
                          : (fraction & f.Quiet()) != 0 ? Kind::QuietNan
                                                        : Kind::SignallingNan;
        } else {
            number.kind = Kind::Finite;
            number.mantissa = (std::uint64_t{1} << f.fraction_bits | fraction) << (63 - f.fraction_bits);
            number.exponent = static_cast<int>(biased) + f.MinExponent() - 1;
        }
        return number;
    }

    std::uint64_t Invalid(Format f) {
        exceptions_ |= kInvalid;
        return f.DefaultNan();
    }

    std::uint64_t Nan(std::uint64_t value, const Number& number, Format f) {
        if (number.kind == Kind::SignallingNan) exceptions_ |= kInvalid;
        return Bit(fpscr_, 25) ? f.DefaultNan() : value | f.Quiet();
    }

    bool Nans(std::uint64_t a, const Number& x, std::uint64_t b, const Number& y, Format f, std::uint64_t& result) {
        if (!x.IsNan() && !y.IsNan()) return false;
        const bool first = x.kind == Kind::SignallingNan || (y.kind != Kind::SignallingNan && x.IsNan());
        result = first ? Nan(a, x, f) : Nan(b, y, f);
        return true;
    }

    static bool RoundsUp(bool sign, bool odd, std::uint64_t rest, Rounding rounding) {
        constexpr std::uint64_t kMiddle = std::uint64_t{1} << 63;
        switch (rounding) {
        case Rounding::Nearest: return rest > kMiddle || (rest == kMiddle && odd);
        case Rounding::Up: return rest != 0 && !sign;
        case Rounding::Down: return rest != 0 && sign;
        default: return false;
        }
    }

    // value * 2^exponent, where bit 0 of a value with many digits may be sticky.
    std::uint64_t Round(bool sign, Wide value, int exponent, Format f, Rounding rounding) {
        const auto high = static_cast<std::uint64_t>(value >> 64);
        const int top =
            high != 0 ? 127 - std::countl_zero(high) : 63 - std::countl_zero(static_cast<std::uint64_t>(value));
        const int magnitude = top + exponent;
        const bool half = f.exponent_bits == 5;
        if (magnitude < f.MinExponent() && !half && Bit(fpscr_, 24)) {
            exceptions_ |= kUnderflow;
            return f.Sign(sign);
        }
        int biased = magnitude - f.MinExponent() + 1;
        int dropped = 127 - f.fraction_bits;  // with bit 127 as the leading one
        if (biased < 0) dropped -= biased;
        if (biased <= 0) {
            dropped += 1;
            biased = 0;
        }
        value <<= 127 - top;
        // Digits below the result, with the first of them in bit 63.
        std::uint64_t digits = 0;
        std::uint64_t rest = 0;
        if (dropped >= 64) {
            const Wide shifted = ShiftRight(value, dropped - 64);
            digits = static_cast<std::uint64_t>(shifted >> 64);
            rest = static_cast<std::uint64_t>(shifted);
        }
        if (biased == 0 && rest != 0) exceptions_ |= kUnderflow;
        if (RoundsUp(sign, (digits & 1) != 0, rest, rounding)) {
            ++digits;
            if (digits == std::uint64_t{1} << f.fraction_bits) biased = 1;
            if (digits == std::uint64_t{2} << f.fraction_bits) {
                ++biased;
                digits >>= 1;
            }
        }
        if (half && Bit(fpscr_, 26)) {
            if (biased > static_cast<int>(f.MaxBiased())) {
                exceptions_ |= kInvalid;
                return f.Sign(sign) | 0x7FFF;
            }
        } else if (biased >= static_cast<int>(f.MaxBiased())) {
            exceptions_ |= kOverflow | kInexact;
            const bool infinite = rounding == Rounding::Nearest || (rounding == Rounding::Up && !sign) ||
                                  (rounding == Rounding::Down && sign);
            return f.Infinity(sign) - (infinite ? 0 : 1);
        }
        if (rest != 0) exceptions_ |= kInexact;
        return f.Sign(sign) | static_cast<std::uint64_t>(biased) << f.fraction_bits | f.Fraction(digits);
    }

    std::uint32_t fpscr_;
    std::uint32_t exceptions_ = 0;
};

bool HasVectorForm(VfpOp op) {
    return op >= VfpOp::Mla && op <= VfpOp::Sqrt;
}

std::uint64_t Load(const Context& context, unsigned word, bool wide) {
    const std::uint32_t* const at = context.vfp.regs.data() + word;
    return wide ? std::uint64_t{at[1]} << 32 | at[0] : at[0];
}

void Store(Context& context, unsigned word, bool wide, std::uint64_t value) {
    context.vfp.regs[word] = static_cast<std::uint32_t>(value);
    if (wide) context.vfp.regs[word + 1] = static_cast<std::uint32_t>(value >> 32);
}

std::uint64_t Arithmetic(Calculator& calculator, VfpOp op, Format f, std::uint64_t d, std::uint64_t n,
                         std::uint64_t m) {
    const std::uint64_t sign = f.Sign(true);
    switch (op) {
    case VfpOp::Mla: return calculator.Add(d, calculator.Multiply(n, m, f), f);
    case VfpOp::Mls: return calculator.Add(d, calculator.Multiply(n, m, f) ^ sign, f);
    case VfpOp::Nmla: return calculator.Add(d ^ sign, calculator.Multiply(n, m, f) ^ sign, f);
    case VfpOp::Nmls: return calculator.Add(d ^ sign, calculator.Multiply(n, m, f), f);
    case VfpOp::Mul: return calculator.Multiply(n, m, f);
    case VfpOp::Nmul: return calculator.Multiply(n, m, f) ^ sign;
    case VfpOp::Add: return calculator.Add(n, m, f);
    case VfpOp::Sub: return calculator.Add(n, m, f, true);
    case VfpOp::Div: return calculator.Divide(n, m, f);
    case VfpOp::Abs: return m & ~sign;
    case VfpOp::Neg: return m ^ sign;
    case VfpOp::Sqrt: return calculator.SquareRoot(m, f);
    default: return m;
    }
}

// Registers of a vector operation stay within a bank of eight words.
unsigned NextInBank(unsigned word, unsigned words) {
    return (word & ~7U) | ((word + words) & 7);
}

}  // namespace

namespace {
// The estimate is the rounded reciprocal (square root) at the midpoint of the input bin.
unsigned Estimate(unsigned input, bool sqrt) {
    if (!sqrt) return ((1U << 19) / (2 * input + 1) + 1) / 2;
    const unsigned a = input < 256 ? 2 * input + 1 : 2 * (input | 1);
    unsigned result = 256;
    for (unsigned bit = 128; bit; bit >>= 1) {
        const unsigned trial = 2 * (result + bit) - 1;
        if (a * trial * trial < (1U << 28)) result += bit;
    }
    return result;
}

std::uint32_t FloatEstimate(std::uint32_t y, bool sqrt, std::uint32_t& flags) {
    const unsigned exp = Bits(y, 30, 23), sign = y & 0x80000000;
    if (exp == 0) {
        flags |= kDivideByZero;
        if (y & 0x7FFFFF) flags |= kInputDenormal;
        return sign | 0x7F800000;
    }
    if (exp == 255 && (y & 0x7FFFFF)) {
        if (!Bit(y, 22)) flags |= kInvalid;
        return 0x7FC00000;
    }
    if (sqrt && sign) {
        flags |= kInvalid;
        return 0x7FC00000;
    }
    if (exp == 255) return sign;
    if (!sqrt && exp >= 253) {
        flags |= kUnderflow;
        return sign;
    }
    const unsigned input = (256 + Bits(y, 22, 15)) >> unsigned(sqrt && (exp & 1));
    const unsigned exponent = sqrt ? (380 - exp) / 2 : 253 - exp;
    return sign | (exponent << 23) | ((Estimate(input, sqrt) & 255) << 15);
}
}  // namespace

std::uint32_t NeonFloat(const NeonFields& f, std::uint32_t x, std::uint32_t y, std::uint32_t acc,
                        std::uint32_t& fpscr) {
    using enum NeonOp;
    Calculator calc(0x03000000 | (fpscr & 0x04000000));  // StandardFPSCRValue, retaining AHP
    const auto flush = [&](std::uint32_t a) {
        if ((a & 0x7FFFFFFF) >= 0x800000 || !(a & 0x7FFFFFFF)) return a;
        fpscr |= kInputDenormal;
        return a & 0x80000000;
    };
    const auto run = [&]() -> std::uint64_t {
        switch (f.op) {
        case Recpe:
        case Rsqrte:
            if (y < (f.op == Recpe ? 0x80000000U : 0x40000000U)) return ~0U;
            return Estimate(y >> 23, f.op == Rsqrte) << 23;
        case FRecpe:
        case FRsqrte: return FloatEstimate(y, f.op == FRsqrte, fpscr);
        case FAdd:
        case FPAdd: return calc.Add(x, y, kSingle);
        case FSub: return calc.Add(x, y, kSingle, true);
        case FAbd: return calc.Add(x, y, kSingle, true) & 0x7FFFFFFF;
        case FMla:
        case FMls: return calc.Add(acc, calc.Multiply(x, y, kSingle), kSingle, f.op == FMls);
        case FMul: return calc.Multiply(x, y, kSingle);
        case Recps:
        case Rsqrts: {
            x = flush(x);
            y = flush(y);
            const bool root = f.op == Rsqrts;
            if (((x << 1) == 0 && (y << 1) == 0xFF000000) || ((y << 1) == 0 && (x << 1) == 0xFF000000))
                return root ? 0x3FC00000 : 0x40000000;
            const auto diff = calc.Add(root ? 0x40400000 : 0x40000000, calc.Multiply(x, y, kSingle), kSingle, true);
            return root ? calc.Multiply(diff, 0x3F000000, kSingle) : diff;
        }
        case FAbs: return y & 0x7FFFFFFF;
        case FNeg: return y ^ 0x80000000;
        case FromHalf: return calc.Convert(y & 65535, kHalf, kSingle);
        case ToHalf: return calc.Convert(y, kSingle, kHalf);
        case ToFixed: return calc.ToFixed(y, kSingle, f.shift, 32, !f.u, Rounding::Zero);
        case FromFixed:
            return calc.FromFixed(f.u ? std::int64_t(y) : std::int32_t(y), f.shift, kSingle, Rounding::Nearest);
        case FMax:
        case FMin:
        case FPMax:
        case FPMin: {
            const auto order = calc.Compare(x, y, kSingle, false) >> 28;
            if (order == 3) return 0x7FC00000;
            x = flush(x);
            y = flush(y);
            const bool max = f.op == FMax || f.op == FPMax;
            if (order == 6) return max ? x & y : x | y;
            return (order == 2) == max ? x : y;
        }
        default: break;
        }
        if (f.op >= FGtZ) {
            x = y;
            y = 0;
        }
        if (f.op == FACge || f.op == FACgt) {
            x &= 0x7FFFFFFF;
            y &= 0x7FFFFFFF;
        }
        const auto order = calc.Compare(x, y, kSingle, f.op != FEq && f.op != FEqZ) >> 28;
        switch (f.op) {
        case FEq:
        case FEqZ: return -(order == 6);
        case FGe:
        case FACge:
        case FGeZ: return -(order == 2 || order == 6);
        case FLeZ: return -(order == 8 || order == 6);
        case FLtZ: return -(order == 8);
        default: return -(order == 2);
        }
    };
    const auto result = static_cast<std::uint32_t>(run());
    fpscr |= calc.Exceptions();
    return result;
}

VfpFields DecodeVfpData(std::uint32_t word) noexcept {
    const bool wide = Bit(word, 8);
    const std::uint32_t vd = Bits(word, 15, 12);
    const std::uint32_t vn = Bits(word, 19, 16);
    const std::uint32_t vm = Bits(word, 3, 0);
    const bool b7 = Bit(word, 7);
    const bool b6 = Bit(word, 6);
    VfpFields f;
    f.wide = wide;
    f.d = VfpWord(vd, Bit(word, 22), wide);
    f.n = VfpWord(vn, b7, wide);
    f.m = VfpWord(vm, Bit(word, 5), wide);
    switch (Bits(word, 23, 23) << 2 | Bits(word, 21, 20)) {
    case 0: f.op = b6 ? VfpOp::Mls : VfpOp::Mla; return f;
    case 1: f.op = b6 ? VfpOp::Nmla : VfpOp::Nmls; return f;
    case 2: f.op = b6 ? VfpOp::Nmul : VfpOp::Mul; return f;
    case 3: f.op = b6 ? VfpOp::Sub : VfpOp::Add; return f;
    case 4:
        if (!b6) f.op = VfpOp::Div;
        return f;
    case 7: break;
    default: return f;  // fused multiply-accumulate is VFPv4
    }
    if (!b6) {
        if ((word & 0xA0) != 0) return f;
        const std::uint32_t imm8 = vn << 4 | vm;
        const std::uint32_t sign = imm8 >> 7 << 31;
        const bool b = Bit(imm8, 6);
        f.op = VfpOp::Immediate;
        f.immediate = wide ? sign | (b ? 0x3FC00000U : 0x40000000U) | Bits(imm8, 5, 0) << 16
                           : sign | (b ? 0x3E000000U : 0x40000000U) | Bits(imm8, 5, 0) << 19;
        return f;
    }
    const std::uint8_t single_m = VfpWord(vm, Bit(word, 5), false);
    const std::uint8_t single_d = VfpWord(vd, Bit(word, 22), false);
    switch (vn) {
    case 0: f.op = b7 ? VfpOp::Abs : VfpOp::Move; break;
    case 1: f.op = b7 ? VfpOp::Sqrt : VfpOp::Neg; break;
    case 2:
    case 3:
        if (wide) break;
        f.op = vn == 2 ? VfpOp::FromHalf : VfpOp::ToHalf;
        f.option = b7;
        break;
    case 4:
    case 5:
        if (vn == 5 && (word & 0x2F) != 0) break;
        f.op = vn == 4 ? VfpOp::Compare : VfpOp::CompareZero;
        f.option = b7;
        break;
    case 7:
        if (!b7) break;
        f.op = wide ? VfpOp::ToSingle : VfpOp::ToDouble;
        f.d = VfpWord(vd, Bit(word, 22), !wide);
        break;
    case 8:
        f.op = VfpOp::FromInt;
        f.is_signed = b7;
        f.m = single_m;
        break;
    case 10:
    case 11:
    case 14:
    case 15: {
        f.width = b7 ? 32 : 16;
        const std::uint32_t imm = vm << 1 | Bits(word, 5, 5);
        if (imm > f.width) break;
        f.op = vn < 12 ? VfpOp::FromFixed : VfpOp::ToFixed;
        f.is_signed = !Bit(vn, 0);
        f.fraction = static_cast<std::uint8_t>(f.width - imm);
        f.m = f.d;
        break;
    }
    case 12:
    case 13:
        f.op = VfpOp::ToInt;
        f.is_signed = Bit(vn, 0);
        f.option = b7;
        f.d = single_d;
        break;
    default: break;
    }
    return f;
}

bool ExecuteVfpData(Context& context, std::uint32_t word) noexcept {
    const VfpFields f = DecodeVfpData(word);
    const Format format = f.wide ? kDouble : kSingle;
    const std::uint64_t m = Load(context, f.m, f.wide);
    Calculator calculator(context.vfp.fpscr);
    switch (f.op) {
    case VfpOp::Unsupported: return false;
    case VfpOp::Compare:
    case VfpOp::CompareZero:
        context.fpscr_nzcv =
            calculator.Compare(Load(context, f.d, f.wide), f.op == VfpOp::Compare ? m : 0, format, f.option);
        break;
    case VfpOp::FromHalf:
        Store(context, f.d, false, calculator.Convert((f.option ? m >> 16 : m) & 0xFFFF, kHalf, kSingle));
        break;
    case VfpOp::ToHalf: {
        const std::uint64_t half = calculator.Convert(m, kSingle, kHalf);
        std::uint32_t& d = context.vfp.regs[f.d];
        d = static_cast<std::uint32_t>(f.option ? (d & 0xFFFF) | half << 16 : (d & 0xFFFF0000) | half);
        break;
    }
    case VfpOp::ToDouble: Store(context, f.d, true, calculator.Convert(m, kSingle, kDouble)); break;
    case VfpOp::ToSingle: Store(context, f.d, false, calculator.Convert(m, kDouble, kSingle)); break;
    case VfpOp::FromInt: {
        const std::uint32_t value = context.vfp.regs[f.m];
        const std::int64_t integer = f.is_signed ? static_cast<std::int32_t>(value) : std::int64_t{value};
        Store(context, f.d, f.wide, calculator.FromFixed(integer, 0, format, calculator.Mode()));
        break;
    }
    case VfpOp::ToInt:
        Store(context, f.d, false,
              calculator.ToFixed(m, format, 0, 32, f.is_signed, f.option ? Rounding::Zero : calculator.Mode()));
        break;
    case VfpOp::FromFixed: {
        const std::uint32_t value = context.vfp.regs[f.m] << (32 - f.width);
        const std::int64_t integer =
            f.is_signed ? static_cast<std::int32_t>(value) >> (32 - f.width) : std::int64_t{value >> (32 - f.width)};
        Store(context, f.d, f.wide, calculator.FromFixed(integer, f.fraction, format, Rounding::Nearest));
        break;
    }
    case VfpOp::ToFixed: {  // extended to the size of the register
        const std::uint32_t value = calculator.ToFixed(m, format, f.fraction, f.width, f.is_signed, Rounding::Zero);
        const bool negative = f.is_signed && Bit(value, f.width - 1U);
        Store(context, f.d, f.wide, value | (negative ? ~std::uint64_t{0} << 32 : 0));
        break;
    }
    default: {
        static_assert(VfpOp::Mla < VfpOp::Sqrt);
        unsigned count = HasVectorForm(f.op) ? Bits(context.vfp.fpscr, 18, 16) + 1 : 1;
        const unsigned words = f.wide ? 2 : 1;
        const unsigned step = words * (Bits(context.vfp.fpscr, 21, 20) == 3 ? 2 : 1);
        unsigned d = f.d;
        unsigned n = f.n;
        unsigned source = f.m;
        // The first bank of either half of the file holds scalars.
        const auto scalar = [](unsigned reg) { return (reg & 0x18) == 0; };
        if (scalar(d)) count = 1;
        const bool same_source = scalar(source);
        const std::uint64_t immediate = f.wide ? std::uint64_t{f.immediate} << 32 : f.immediate;
        for (; count != 0; --count) {
            const std::uint64_t operand = f.op == VfpOp::Immediate ? immediate : Load(context, source, f.wide);
            Store(context, d, f.wide,
                  Arithmetic(calculator, f.op, format, Load(context, d, f.wide), Load(context, n, f.wide), operand));
            d = NextInBank(d, step);
            n = NextInBank(n, step);
            if (!same_source) source = NextInBank(source, step);
        }
        break;
    }
    }
    context.vfp.fpscr |= calculator.Exceptions();
    return true;
}

}  // namespace fastarm
