#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

struct bignum_st;
struct bignum_ctx;

namespace ogplay::core {
class CapabilityLedger;
}

namespace ogplay::runtime::dexvm {
// Per-VM checked NativeBN tokens; all access is serialized by the VM execution lock.
class BigIntRuntime final {
   public:
       explicit BigIntRuntime(core::CapabilityLedger* ledger = nullptr) : ledger_(ledger) {}

       std::uint64_t New();
       bignum_st& Require(std::uint64_t token);
       const bignum_st& Require(std::uint64_t token) const;
       bignum_ctx& Context();
       void Free(std::uint64_t token);
       void Sweep(std::uint64_t token) noexcept;

       std::size_t Size() const noexcept { return values_.size(); }

       // Diagnostics/test conveniences; no second integer representation.
       std::string ToString(std::uint64_t token, unsigned radix) const;
       int FromDecimal(std::uint64_t token, std::string_view text);
       static void CheckResult(bool success);

   private:
       struct NumberDeleter {
           void operator()(bignum_st* value) const noexcept;
       };

       struct ContextDeleter {
           void operator()(bignum_ctx* context) const noexcept;
       };

       core::CapabilityLedger* ledger_{};
       std::uint64_t next_{1};
       std::unordered_map<std::uint64_t, std::unique_ptr<bignum_st, NumberDeleter>> values_;
       std::unique_ptr<bignum_ctx, ContextDeleter> context_;
};
}  // namespace ogplay::runtime::dexvm
