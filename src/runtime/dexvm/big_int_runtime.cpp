#include "ogplay/runtime/dexvm/big_int_runtime.h"

#include <limits>
#include <utility>

#include "ogplay/core/capability_ledger.h"
#include "ogplay/runtime/dexvm/interpreter.h"

#if OGPLAY_HAS_HOST_BIGNUM
#include <openssl/bn.h>
#include <openssl/err.h>
#endif

namespace ogplay::runtime::dexvm {
namespace {
[[maybe_unused, noreturn]] void Unavailable() {
    throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "NativeBN requires host OpenSSL"};
}
}  // namespace

void BigIntRuntime::NumberDeleter::operator()(bignum_st* value) const noexcept {
#if OGPLAY_HAS_HOST_BIGNUM
    BN_free(value);
#else
    static_cast<void>(value);
#endif
}

void BigIntRuntime::ContextDeleter::operator()(bignum_ctx* context) const noexcept {
#if OGPLAY_HAS_HOST_BIGNUM
    BN_CTX_free(context);
#else
    static_cast<void>(context);
#endif
}

void BigIntRuntime::CheckResult(bool success) {
#if OGPLAY_HAS_HOST_BIGNUM
    if (success) return;
    const auto error = ERR_get_error();
    while (ERR_get_error()) {
    }
    char message[256]{};
    ERR_error_string_n(error, message, sizeof(message));
    const auto reason = ERR_GET_REASON(error);
    if (reason == BN_R_DIV_BY_ZERO) throw VmJavaThrow{"Ljava/lang/ArithmeticException;", "BigInteger division by zero"};
    if (reason == BN_R_NO_INVERSE) throw VmJavaThrow{"Ljava/lang/ArithmeticException;", "BigInteger not invertible"};
    if (reason == ERR_R_MALLOC_FAILURE) throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", message};
    throw VmJavaThrow{"Ljava/lang/ArithmeticException;", error ? message : "BIGNUM operation failed"};
#else
    static_cast<void>(success);
    Unavailable();
#endif
}
std::uint64_t BigIntRuntime::New() {
#if OGPLAY_HAS_HOST_BIGNUM
    ERR_clear_error();
    if (next_ == std::numeric_limits<std::uint64_t>::max())
        throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", "NativeBN token space exhausted"};
    std::unique_ptr<bignum_st, NumberDeleter> value(BN_new());
    CheckResult(value != nullptr);
    const auto token = next_++;
    values_.emplace(token, std::move(value));
    return token;
#else
    if (ledger_) ledger_->RecordUnimplemented("dexvm.native_bn.unavailable", 0);
    Unavailable();
#endif
}

bignum_st& BigIntRuntime::Require(std::uint64_t token) {
    return const_cast<bignum_st&>(std::as_const(*this).Require(token));
}

const bignum_st& BigIntRuntime::Require(std::uint64_t token) const {
    const auto found = values_.find(token);
    if (found == values_.end())
        throw VmJavaThrow{"Ljava/lang/IllegalStateException;", "invalid NativeBN token"};
    return *found->second;
}

bignum_ctx& BigIntRuntime::Context() {
#if OGPLAY_HAS_HOST_BIGNUM
    if (!context_) {
        context_.reset(BN_CTX_new());
        CheckResult(context_ != nullptr);
    }
    return *context_;
#else
    Unavailable();
#endif
}
void BigIntRuntime::Free(std::uint64_t token) {
    static_cast<void>(Require(token));
    values_.erase(token);
}
void BigIntRuntime::Sweep(std::uint64_t token) noexcept { values_.erase(token); }

std::string BigIntRuntime::ToString(std::uint64_t token, unsigned radix) const {
#if OGPLAY_HAS_HOST_BIGNUM
    ERR_clear_error();
    const auto& value = Require(token);
    if (radix != 10 && radix != 16)
        throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "NativeBN string radix must be 10 or 16"};
    auto* text = radix == 10 ? BN_bn2dec(&value) : BN_bn2hex(&value);
    CheckResult(text != nullptr);
    const std::unique_ptr<char, decltype([](char* p) { OPENSSL_free(p); })> owned(text);
    return text;
#else
    static_cast<void>(token);
    static_cast<void>(radix);
    Unavailable();
#endif
}

int BigIntRuntime::FromDecimal(std::uint64_t token, std::string_view text) {
#if OGPLAY_HAS_HOST_BIGNUM
    ERR_clear_error();
    // This convenience is for small diagnostic/test values. Guest parsing has its own ledger precheck.
    if (text.size() > 1048576)
        throw VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "integer input exceeds value codec limit"};
    auto& value = Require(token);
    auto* parsed = static_cast<BIGNUM*>(nullptr);
    const auto count = BN_dec2bn(&parsed, std::string(text).c_str());
    const std::unique_ptr<bignum_st, NumberDeleter> owned(parsed);
    if (!count) {
        if (ERR_peek_error()) CheckResult(false);
        return 0;
    }
    BN_swap(&value, parsed);
    return count;
#else
    static_cast<void>(token);
    static_cast<void>(text);
    Unavailable();
#endif
}
}  // namespace ogplay::runtime::dexvm
