#pragma once

#include "ogplay/runtime/common/guest_address_layout.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/base/logger.h"
#include "ogplay/memory/address.h"
#include "ogplay/runtime/boundary/android_api.h"

namespace ogplay::runtime {

enum class BoundarySymbolKind : std::uint8_t { function, data };

struct BionicHleSymbol final {
    std::string library;
    std::string symbol;
    memory::GuestAddress address;
    BoundarySymbolKind kind{BoundarySymbolKind::function};
    std::uint32_t size{4U};
};

class BionicHleSymbolProvider final : public base::GuestSymbolProvider {
public:
    explicit BionicHleSymbolProvider(std::span<const BionicHleSymbol> symbols, AndroidApi api = AndroidApi::api19);

    [[nodiscard]] std::optional<memory::GuestAddress> Lookup(
        std::string_view library, std::string_view symbol) const;
    [[nodiscard]] std::optional<memory::GuestAddress> LookupAny(
        std::string_view symbol) const;
    [[nodiscard]] std::vector<BionicHleSymbol> Exports(
        std::string_view library) const;
    [[nodiscard]] std::optional<base::SymbolizedAddress> Resolve(std::uint64_t address) const override;

private:
    AndroidApi api_;
    std::vector<BionicHleSymbol> symbols_;
};

}  // namespace ogplay::runtime
