// java.math natives backed by per-VM host OpenSSL BIGNUMs.
#include "catalog.h"
#include "shared.h"

#include "ogplay/runtime/dexvm/intrinsic_builder.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

#if OGPLAY_HAS_HOST_BIGNUM
#include <openssl/bn.h>
#include <openssl/err.h>
#endif

namespace ogplay::runtime::dexvm::intrinsics {
using namespace detail;

namespace {

enum class BnOp {
    add,
    add_word,
    bin2bn,
    bn2bin,
    bn2dec,
    bn2hex,
    cmp,
    copy,
    dec2bn,
    div,
    exp,
    free,
    gcd,
    generate_prime,
    hex2bn,
    is_bit_set,
    is_prime,
    mod_exp,
    mod_inverse,
    mod_word,
    mul,
    mul_word,
    new_value,
    nnmod,
    set_negative,
    shift,
    sub,
    bit_length,
    bn2ints,
    ints2bn,
    long_int,
    put_long,
    put_ulong,
    sign,
    twos2bn,
};

#if OGPLAY_HAS_HOST_BIGNUM
constexpr std::uint64_t kMaxBytes = 1048576;
constexpr std::uint64_t kMaxBits = kMaxBytes * 8;
constexpr std::uint64_t kLegacyWork64 = 4194304;
constexpr std::uint64_t kModularWork64 = UINT64_C(1) << 28;
constexpr std::uint64_t kPrimeWork64 = UINT64_C(1) << 33;

// Host TLS and NativeBN share this thread's ERR queue. Never consume a TLS error
// as a BN failure, and drain all BN errors on every exit, including Java throws.
struct ErrorScope final {
    ErrorScope() { ERR_clear_error(); }

    ~ErrorScope() { ERR_clear_error(); }
};

[[noreturn]] void BudgetExceeded(IntrinsicContext& c) {
    if (auto* ledger = c.vm.Ledger()) ledger->RecordUnimplemented("dexvm.native_bn.budget", 0);
    throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "NativeBN resource budget exceeded"};
}

void BitsBudget(IntrinsicContext& c, std::uint64_t bits) {
    if (bits > kMaxBits) BudgetExceeded(c);
}

void WorkBudget(IntrinsicContext& c, std::uint64_t limit, std::initializer_list<std::uint64_t> factors) {
    // Zero work must remain free even if an earlier factor alone exceeds the limit.
    for (const auto factor : factors)
        if (!factor) return;
    std::uint64_t work = 1;
    for (const auto factor : factors) {
        if (factor > limit / work) BudgetExceeded(c);
        work *= factor;
    }
}

std::uint64_t Bits(const BIGNUM* value) {
    return static_cast<std::uint64_t>(BN_num_bits(value));
}

std::uint64_t Limbs64(const BIGNUM* value) {
    return (Bits(value) + 63) / 64;
}

void LegacyProductBudget(IntrinsicContext& c, std::uint64_t a_bits, std::uint64_t b_bits, std::uint64_t scale = 1) {
    // Round the old 32-bit-limb estimate to 64-bit products. This preserves every
    // previously admitted input, including odd limb counts at the boundary.
    const auto work64 = (scale * ((a_bits + 31) / 32) * ((b_bits + 31) / 32) + 3) / 4;
    if (work64 > kLegacyWork64) BudgetExceeded(c);
}

std::uint64_t Token(IntrinsicContext& c, std::size_t index) {
    return static_cast<std::uint64_t>(c.arguments[index].AsLong());
}

std::array<BIGNUM*, 4> Handles(IntrinsicContext& c, std::initializer_list<std::size_t> indices) {
    constexpr std::array messages{"Mandatory handle (first) passed as null", "Mandatory handle (second) passed as null",
                                  "Mandatory handle (third) passed as null",
                                  "Mandatory handle (fourth) passed as null"};
    std::size_t i = 0;
    for (auto index : indices) {
        if (!Token(c, index)) throw VmJavaThrow{"Ljava/lang/NullPointerException;", messages[i]};
        ++i;
    }
    std::array<BIGNUM*, 4> result{};
    i = 0;
    for (auto index : indices) {
        auto* value = &c.vm.BigInts().Require(Token(c, index));
        BitsBudget(c, Bits(value));
        result[i++] = value;
    }
    return result;
}

struct Scratch final {
    BN_CTX* ctx;

    explicit Scratch(IntrinsicContext& c) : ctx(&c.vm.BigInts().Context()) { BN_CTX_start(ctx); }

    ~Scratch() { BN_CTX_end(ctx); }

    BIGNUM* Get() const {
        auto* value = BN_CTX_get(ctx);
        BigIntRuntime::CheckResult(value != nullptr);
        return value;
    }
};

int ReadCount(IntrinsicContext& c, JniPrimitiveKind kind) {
    const auto array = IntrinsicCall(c).NonNullRef(0, "integer array");
    const auto count = c.arguments[1].AsInt();
    if (c.vm.Model().PrimitiveArrayKind(array) != kind)
        throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "wrong integer array type"};
    if (count < 0 || count > c.vm.Model().ArrayLength(array))
        throw VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "integer input length"};
    if (static_cast<std::uint64_t>(count) > kMaxBytes / (kind == JniPrimitiveKind::integer ? 4 : 1)) BudgetExceeded(c);
    return count;
}

// Only the deprecated prime interfaces need suppression; the rest use supported APIs.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
int IsPrime(const BIGNUM* p, int checks, BN_CTX* ctx) {
    return BN_is_prime_ex(p, checks, ctx, nullptr);
}

int GeneratePrime(BIGNUM* p, int bits, int safe, const BIGNUM* add, const BIGNUM* rem) {
    return BN_generate_prime_ex(p, bits, safe, add, rem, nullptr);
}
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

VmValue ExecuteBn(IntrinsicContext& c, BnOp op) {
    const ErrorScope errors;
    const auto check = [](bool ok) { BigIntRuntime::CheckResult(ok); };
    switch (op) {
    case BnOp::new_value: return VmValue::Long(static_cast<std::int64_t>(c.vm.BigInts().New()));
    case BnOp::free:
        Handles(c, {0});
        c.vm.BigInts().Free(Token(c, 0));
        break;
    case BnOp::cmp: {
        const auto [a, b, unused1, unused2] = Handles(c, {0, 1});
        return VmValue::Int(BN_cmp(a, b));
    }
    case BnOp::copy: {
        const auto h = Handles(c, {0, 1});
        check(BN_copy(h[0], h[1]) != nullptr);
        break;
    }
    case BnOp::put_long:
    case BnOp::put_ulong: {
        auto* value = Handles(c, {0})[0];
        const auto raw = c.arguments[1].AsLong();
        const bool negative = op == BnOp::put_long ? raw < 0 : c.arguments[2].AsInt() != 0;
        const auto magnitude = op == BnOp::put_long && raw < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(raw)
                                                               : static_cast<std::uint64_t>(raw);
        std::array<unsigned char, 8> bytes{};
        for (unsigned i = 0; i < 8; ++i)
            bytes[i] = static_cast<unsigned char>(magnitude >> (i * 8));
        check(BN_lebin2bn(bytes.data(), 8, value) != nullptr);
        BN_set_negative(value, negative);
        break;
    }
    case BnOp::dec2bn:
    case BnOp::hex2bn: {
        auto* destination = Handles(c, {0})[0];
        const auto text_ref = IntrinsicCall(c).NonNullRef(1, op == BnOp::dec2bn ? "decimal string" : "hex string");
        // Check UTF-16 length before allocating a UTF-8 snapshot as well.
        if (c.vm.Model().StringChars(text_ref).size() > kMaxBytes) BudgetExceeded(c);
        const auto text = c.vm.StringUtf8(text_ref);
        if (text.size() > kMaxBytes) BudgetExceeded(c);
        if (op == BnOp::dec2bn) {
            const auto chunks = (text.size() + 8) / 9;
            WorkBudget(c, kLegacyWork64 * 8, {chunks, chunks + 1});
        }
        // BN_*2bn leaves the pointer supplied to it unchanged for non-empty
        // storage. Parse into BN_CTX scratch so an invalid string preserves r.
        const Scratch scratch(c);
        auto* parsed = scratch.Get();
        const auto count = op == BnOp::dec2bn ? BN_dec2bn(&parsed, text.c_str()) : BN_hex2bn(&parsed, text.c_str());
        if (ERR_peek_error()) check(false);
        if (count) {
            BitsBudget(c, Bits(parsed));
            BN_swap(destination, parsed);
        }
        return VmValue::Int(count);
    }
    case BnOp::bin2bn:
    case BnOp::twos2bn:
    case BnOp::ints2bn: {
        auto* destination = Handles(c, {op == BnOp::twos2bn ? 2U : 3U})[0];
        const auto count = ReadCount(c, op == BnOp::ints2bn ? JniPrimitiveKind::integer : JniPrimitiveKind::byte);
        const bool little = op == BnOp::ints2bn;
        std::vector<unsigned char> bytes(static_cast<std::size_t>(count) * (little ? 4 : 1));
        bool negative = op != BnOp::twos2bn && c.arguments[2].AsInt() != 0;
        if (little) {
            for (int i = 0; i < count; ++i) {
                const auto word = static_cast<std::uint32_t>(c.vm.Model().GetPrimitiveElement(c.arguments[0].ref, i));
                for (unsigned j = 0; j < 4; ++j)
                    bytes[static_cast<std::size_t>(i) * 4 + j] = static_cast<unsigned char>(word >> (j * 8));
            }
        } else {
            const auto source = c.vm.Model().ReadByteRegion(c.arguments[0].ref, 0, count);
            for (std::size_t i = 0; i < source.size(); ++i)
                bytes[i] = std::to_integer<unsigned char>(source[i]);
            if (op == BnOp::twos2bn && !bytes.empty() && (bytes[0] & 128)) {
                negative = true;
                unsigned carry = 1;
                for (auto i = bytes.size(); i > 0; --i) {
                    const auto word = (bytes[i - 1] ^ 255U) + carry;
                    bytes[i - 1] = static_cast<unsigned char>(word);
                    carry = word >> 8;
                }
            }
        }
        check((little ? BN_lebin2bn(bytes.data(), static_cast<int>(bytes.size()), destination)
                      : BN_bin2bn(bytes.data(), static_cast<int>(bytes.size()), destination)) != nullptr);
        BN_set_negative(destination, negative);
        break;
    }
    case BnOp::bn2bin:
    case BnOp::bn2ints: {
        auto* value = Handles(c, {0})[0];
        const auto count = BN_num_bytes(value);
        const bool little = op == BnOp::bn2ints;
        if (little && !count) return VmValue::Ref(VmObjectRef{});
        const auto size = little ? (count + 3) / 4 : count;
        const auto length = little ? size * 4 : size;
        std::vector<unsigned char> bytes(static_cast<std::size_t>(length));
        check((little ? BN_bn2lebinpad(value, bytes.data(), length) : BN_bn2bin(value, bytes.data())) == length);
        const auto array =
            c.vm.Model().NewPrimitiveArray(c.vm.Linker().ResolveDescriptor(little ? "[I" : "[B"),
                                           little ? JniPrimitiveKind::integer : JniPrimitiveKind::byte, size);
        if (little) {
            for (int i = 0; i < size; ++i) {
                std::uint32_t word = 0;
                for (unsigned j = 0; j < 4; ++j)
                    word |= static_cast<std::uint32_t>(bytes[static_cast<std::size_t>(i) * 4 + j]) << (j * 8);
                c.vm.Model().SetPrimitiveElement(array, i, word);
            }
        } else {
            c.vm.Model().WriteByteRegion(array, 0, std::as_bytes(std::span(bytes)));
        }
        return VmValue::Ref(array);
    }
    case BnOp::bn2dec:
    case BnOp::bn2hex:
        Handles(c, {0});
        return VmValue::Ref(c.vm.NewStringUtf8(c.vm.BigInts().ToString(Token(c, 0), op == BnOp::bn2dec ? 10 : 16)));
    case BnOp::sign: {
        auto* value = Handles(c, {0})[0];
        return VmValue::Int(BN_is_zero(value) ? 0 : BN_is_negative(value) ? -1 : 1);
    }
    case BnOp::set_negative: BN_set_negative(Handles(c, {0})[0], c.arguments[1].AsInt()); break;
    case BnOp::is_bit_set: {
        auto* value = Handles(c, {0})[0];
        return VmValue::Int(BN_is_bit_set(value, c.arguments[1].AsInt()));
    }
    case BnOp::bit_length: {
        auto* value = Handles(c, {0})[0];
        auto bits = BN_num_bits(value);
        if (bits && BN_is_negative(value)) {
            const Scratch scratch(c);
            auto* remainder = scratch.Get();
            check(BN_copy(remainder, value) != nullptr);
            check(BN_clear_bit(remainder, bits - 1) != 0);
            if (BN_is_zero(remainder)) --bits;
        }
        return VmValue::Int(bits);
    }
    case BnOp::long_int: {
        auto* value = Handles(c, {0})[0];
        const Scratch scratch(c);
        auto* low = scratch.Get();
        check(BN_copy(low, value) != nullptr);
        BN_set_negative(low, 0);
        if (Bits(low) > 64) check(BN_mask_bits(low, 64) != 0);
        const auto magnitude = static_cast<std::uint64_t>(BN_get_word(low));
        return VmValue::Long(
            std::bit_cast<std::int64_t>(BN_is_negative(value) ? std::uint64_t{0} - magnitude : magnitude));
    }
    case BnOp::add_word:
    case BnOp::mul_word:
    case BnOp::mod_word: {
        auto* value = Handles(c, {0})[0];
        const auto word = static_cast<std::uint32_t>(c.arguments[1].AsInt());
        if (op == BnOp::mod_word) {
            const auto result = BN_mod_word(value, static_cast<BN_ULONG>(word));
            // API19 returns the 32-bit sentinel without throwing for w == 0.
            if (word && result == static_cast<BN_ULONG>(-1)) check(false);
            return VmValue::Int(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(result)));
        }
        const auto word_bits = static_cast<std::uint64_t>(std::bit_width(word));
        const auto bits = Bits(value);
        BitsBudget(c, op == BnOp::add_word ? std::max(bits, word_bits) + (bits && word_bits ? 1 : 0)
                                           : (bits && word_bits ? bits + word_bits : 0));
        check((op == BnOp::add_word ? BN_add_word(value, word) : BN_mul_word(value, word)) != 0);
        break;
    }
    case BnOp::shift: {
        const auto h = Handles(c, {0, 1});
        const auto n = c.arguments[2].AsInt();
        const auto bits = Bits(h[1]);
        if (!bits || (n < 0 && static_cast<std::uint64_t>(-static_cast<std::int64_t>(n)) >= bits)) {
            BN_zero(h[0]);
            break;
        }
        BitsBudget(c, n >= 0 ? bits + static_cast<std::uint32_t>(n) : bits);
        check((n >= 0 ? BN_lshift(h[0], h[1], n) : BN_rshift(h[0], h[1], -n)) != 0);
        break;
    }
    case BnOp::add:
    case BnOp::sub:
    case BnOp::mul: {
        const auto h = Handles(c, {0, 1, 2});
        const auto a_bits = Bits(h[1]), b_bits = Bits(h[2]);
        BitsBudget(c, op == BnOp::mul ? (a_bits && b_bits ? a_bits + b_bits : 0)
                                      : std::max(a_bits, b_bits) + (a_bits && b_bits ? 1 : 0));
        if (op == BnOp::mul) {
            LegacyProductBudget(c, a_bits, b_bits);
            const Scratch scratch(c);
            check(BN_mul(h[0], h[1], h[2], scratch.ctx) != 0);
        } else
            check((op == BnOp::add ? BN_add(h[0], h[1], h[2]) : BN_sub(h[0], h[1], h[2])) != 0);
        break;
    }
    case BnOp::div: {
        const auto q_token = Token(c, 0), r_token = Token(c, 1);
        if ((!q_token && !r_token) || (q_token && q_token == r_token))
            throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "invalid quotient/remainder destinations"};
        const auto h = Handles(c, {q_token ? 0U : 1U, r_token ? 1U : 0U, 2, 3});
        LegacyProductBudget(c, Bits(h[2]), Bits(h[3]));
        const Scratch scratch(c);
        auto* quotient = scratch.Get();
        auto* remainder = scratch.Get();
        check(BN_div(quotient, remainder, h[2], h[3], scratch.ctx) != 0);
        if (q_token) BN_swap(h[0], quotient);
        if (r_token) BN_swap(h[1], remainder);
        break;
    }
    case BnOp::exp: {
        const auto h = Handles(c, {0, 1, 2});
        const auto a_bits = Bits(h[1]), exponent_bits = Bits(h[2]);
        if (a_bits > 1) {
            if (exponent_bits > 31) BudgetExceeded(c);
            const auto output_bits = a_bits * static_cast<std::uint64_t>(BN_get_word(h[2]));
            BitsBudget(c, output_bits);
            LegacyProductBudget(c, output_bits, output_bits, 2 * (exponent_bits + 1));
        }
        const Scratch scratch(c);
        auto* result = scratch.Get();
        auto* exponent = scratch.Get();
        if (a_bits <= 1) {
            if (!a_bits && exponent_bits)
                BN_zero(result);
            else {
                check(BN_one(result) != 0);
                BN_set_negative(result, BN_is_negative(h[1]) && BN_is_bit_set(h[2], 0));
            }
        } else {
            check(BN_copy(exponent, h[2]) != nullptr);
            BN_set_negative(exponent, 0);  // API19 BN_exp uses the exponent's magnitude.
            check(BN_exp(result, h[1], exponent, scratch.ctx) != 0);
        }
        BN_swap(h[0], result);
        break;
    }
    case BnOp::gcd:
    case BnOp::nnmod:
    case BnOp::mod_inverse:
    case BnOp::mod_exp: {
        const auto h = op == BnOp::mod_exp ? Handles(c, {0, 1, 2, 3}) : Handles(c, {0, 1, 2});
        auto* modulus = op == BnOp::mod_exp ? h[3] : h[2];
        const auto limbs = std::max(Limbs64(h[1]), Limbs64(modulus));
        if (op == BnOp::nnmod)
            WorkBudget(c, kModularWork64, {Limbs64(h[1]), Limbs64(modulus)});
        else if (op == BnOp::mod_exp) {
            WorkBudget(c, kModularWork64, {Limbs64(h[1]), Limbs64(modulus)});
            WorkBudget(c, kModularWork64, {Limbs64(modulus), Limbs64(modulus), 2 * Bits(h[2]) + 1});
        } else
            WorkBudget(c, kModularWork64, {limbs, limbs, std::max(Bits(h[1]), Bits(modulus))});
        // OpenSSL 3.5 returns failure without an ERR entry for a zero modulus.
        if (op == BnOp::mod_exp && BN_is_zero(modulus))
            throw VmJavaThrow{"Ljava/lang/ArithmeticException;", "BigInteger division by zero"};
        const Scratch scratch(c);
        auto* result = scratch.Get();
        if (op == BnOp::gcd)
            check(BN_gcd(result, h[1], h[2], scratch.ctx) != 0);
        else if (op == BnOp::nnmod)
            check(BN_nnmod(result, h[1], modulus, scratch.ctx) != 0);
        else if (op == BnOp::mod_inverse)
            check(BN_mod_inverse(result, h[1], modulus, scratch.ctx) != nullptr);
        else
            check(BN_mod_exp(result, h[1], h[2], modulus, scratch.ctx) != 0);
        BN_swap(h[0], result);
        break;
    }
    case BnOp::is_prime: {
        auto* value = Handles(c, {0})[0];
        const auto checks = c.arguments[1].AsInt();
        WorkBudget(c, kPrimeWork64,
                   {Limbs64(value), Limbs64(value), Bits(value), 2, static_cast<std::uint64_t>(std::max(64, checks))});
        const Scratch scratch(c);
        const auto result = IsPrime(value, checks, scratch.ctx);
        check(result >= 0);
        return VmValue::Int(result != 0);
    }
    case BnOp::generate_prime: {
        auto* destination = Handles(c, {0})[0];
        const auto bits = c.arguments[1].AsInt();
        const auto safe = c.arguments[2].AsInt() != 0;
        const auto add = Token(c, 3) ? Handles(c, {3})[0] : nullptr;
        const auto rem = Token(c, 4) ? Handles(c, {4})[0] : nullptr;
        const auto magnitude_bits =
            std::max({static_cast<std::uint64_t>(std::max(0, bits)), add ? Bits(add) + 1 : 0, rem ? Bits(rem) + 1 : 0});
        BitsBudget(c, magnitude_bits);
        const auto limbs = (magnitude_bits + 63) / 64;
        WorkBudget(c, kPrimeWork64, {limbs, limbs, limbs, magnitude_bits, safe ? 128U : 64U});
        const Scratch scratch(c);
        auto* result = scratch.Get();
        check(GeneratePrime(result, bits, safe, add, rem) != 0);
        BN_swap(destination, result);
        break;
    }
    }
    return VmValue::Void();
}
#else
VmValue ExecuteBn(IntrinsicContext& c, BnOp) {
    static_cast<void>(c.vm.BigInts().New());
    return VmValue::Void();
}
#endif

IntrinsicClassDecl Declare_java_math_NativeBN_Natives() {
    auto b = IntrinsicClassBuilder::Class("Ljava/math/NativeBN;");
    b.MergesBootClass();

    struct Method {
        const char* name;
        const char* signature;
        BnOp operation;
    };

    constexpr Method methods[] = {
        {"BN_add", "(JJJ)V", BnOp::add},
        {"BN_add_word", "(JI)V", BnOp::add_word},
        {"BN_bin2bn", "([BIZJ)V", BnOp::bin2bn},
        {"BN_bn2bin", "(J)[B", BnOp::bn2bin},
        {"BN_bn2dec", "(J)Ljava/lang/String;", BnOp::bn2dec},
        {"BN_bn2hex", "(J)Ljava/lang/String;", BnOp::bn2hex},
        {"BN_cmp", "(JJ)I", BnOp::cmp},
        {"BN_copy", "(JJ)V", BnOp::copy},
        {"BN_dec2bn", "(JLjava/lang/String;)I", BnOp::dec2bn},
        {"BN_div", "(JJJJ)V", BnOp::div},
        {"BN_exp", "(JJJ)V", BnOp::exp},
        {"BN_free", "(J)V", BnOp::free},
        {"BN_gcd", "(JJJ)V", BnOp::gcd},
        {"BN_generate_prime_ex", "(JIZJJJ)V", BnOp::generate_prime},
        {"BN_hex2bn", "(JLjava/lang/String;)I", BnOp::hex2bn},
        {"BN_is_bit_set", "(JI)Z", BnOp::is_bit_set},
        {"BN_is_prime_ex", "(JIJ)Z", BnOp::is_prime},
        {"BN_mod_exp", "(JJJJ)V", BnOp::mod_exp},
        {"BN_mod_inverse", "(JJJ)V", BnOp::mod_inverse},
        {"BN_mod_word", "(JI)I", BnOp::mod_word},
        {"BN_mul", "(JJJ)V", BnOp::mul},
        {"BN_mul_word", "(JI)V", BnOp::mul_word},
        {"BN_new", "()J", BnOp::new_value},
        {"BN_nnmod", "(JJJ)V", BnOp::nnmod},
        {"BN_set_negative", "(JI)V", BnOp::set_negative},
        {"BN_shift", "(JJI)V", BnOp::shift},
        {"BN_sub", "(JJJ)V", BnOp::sub},
        {"bitLength", "(J)I", BnOp::bit_length},
        {"bn2litEndInts", "(J)[I", BnOp::bn2ints},
        {"litEndInts2bn", "([IIZJ)V", BnOp::ints2bn},
        {"longInt", "(J)J", BnOp::long_int},
        {"putLongInt", "(JJ)V", BnOp::put_long},
        {"putULongInt", "(JJZ)V", BnOp::put_ulong},
        {"sign", "(J)I", BnOp::sign},
        {"twosComp2bn", "([BIJ)V", BnOp::twos2bn},
    };
    static_assert(std::size(methods) == 35);
    for (const auto& method : methods)
        b.StaticMethod(
            method.name, method.signature, [op = method.operation](IntrinsicContext& c) { return ExecuteBn(c, op); },
            kAccPublic | kAccNative);
    return std::move(b).Build();
}

}  // namespace

void AppendJavaMath(std::vector<IntrinsicClassDecl>& catalog) {
    catalog.push_back(Declare_java_math_NativeBN_Natives());
}

}  // namespace ogplay::runtime::dexvm::intrinsics
