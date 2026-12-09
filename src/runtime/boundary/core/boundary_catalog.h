#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/memory/address_space.h"
#include "ogplay/runtime/boundary/android_api.h"
#include "ogplay/runtime/boundary/boundary_symbol.h"

namespace ogplay::runtime {

enum class BoundaryExportKind : std::uint8_t {
    public_function,
    public_data,
    private_callable,
};

struct AndroidApiRange final {
    AndroidApi minimum{AndroidApi::api19};
    AndroidApi maximum{AndroidApi::api23};

    [[nodiscard]] bool Contains(AndroidApi api) const noexcept;
};

struct BoundaryExportDescriptor final {
    std::string name;
    std::uint16_t local_id{};
    std::uint8_t parameter_count{};
    AndroidApiRange api{};
    memory::GuestAddress address{};
    BoundaryExportKind kind{BoundaryExportKind::public_function};
    std::uint32_t size{4U};
};

struct BoundaryModuleDescriptor final {
    std::string soname;
    AndroidApiRange api{};
    std::uint32_t first_slot{};
    std::vector<BoundaryExportDescriptor> exports;
};

struct BoundaryExportDefinition final {
    std::string_view name;
    std::uint16_t local_id{};
    std::uint8_t parameter_count{};
    AndroidApiRange api{};
    BoundaryExportKind kind{BoundaryExportKind::public_function};
    memory::GuestAddress data_address{};
    std::uint32_t size{4U};
};

struct BoundaryModuleDefinition final {
    std::string_view soname;
    AndroidApiRange api{};
    std::span<const BoundaryExportDefinition> exports;
};

struct BoundaryLibraryAliasDefinition final {
    std::string_view alias;
    std::string_view target;
    AndroidApiRange api{};
};

struct BoundaryLibraryAliasDescriptor final {
    std::string alias;
    std::string target;
    AndroidApiRange api{};
};

struct BoundaryModuleInstance final {
    const BoundaryModuleDescriptor* descriptor{};
    void* instance{};
};

class BoundaryCatalog final {
public:
    BoundaryCatalog(AndroidApi api, std::span<const BoundaryModuleDefinition> definitions,
                    std::span<const BoundaryLibraryAliasDefinition> aliases = {});

    [[nodiscard]] AndroidApi Api() const noexcept;
    [[nodiscard]] std::span<const BoundaryModuleDescriptor> Modules() const noexcept;
    [[nodiscard]] std::span<const BoundaryLibraryAliasDescriptor> Aliases() const noexcept;
    [[nodiscard]] const BoundaryModuleDescriptor* FindModule(
        std::string_view soname) const noexcept;
    [[nodiscard]] std::uint32_t SlotCount() const noexcept;

private:
    AndroidApi api_{};
    std::vector<BoundaryModuleDescriptor> modules_;
    std::vector<BoundaryLibraryAliasDescriptor> aliases_;
    std::uint32_t slot_count_{};
};

}  // namespace ogplay::runtime
