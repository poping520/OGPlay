#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/loader/relocation.h"
#include "ogplay/loader/symbol_version.h"

namespace ogplay::loader {

struct Elf32LinkModule final {
    std::string name;
    memory::GuestAddress load_bias;
    Elf32DynamicInfo dynamic;
    Elf32SymbolTable symbols;
    std::optional<Elf32SymbolVersionTable> versions;
    std::vector<memory::GuestRange> load_ranges;
};

struct Elf32LinkNamespace final {
    std::vector<Elf32LinkModule> modules;
    std::vector<std::size_t> load_order;
    std::vector<std::size_t> lookup_scope;
    std::vector<std::size_t> global_order;
};

[[nodiscard]] std::string DescribeElf32ModuleAddress(const Elf32LinkNamespace& link_namespace,
                                                     memory::GuestAddress address);

struct Elf32SymbolLocation final {
    std::size_t module_index{};
    std::size_t symbol_index{};
    memory::GuestAddress address;
};

struct Elf32LinkScope final {
    std::size_t root_module{};
    std::vector<std::size_t> load_order;
    std::vector<std::size_t> lookup_scope;
};

struct Elf32LinkNamespaceExtension final {
    Elf32LinkNamespace link_namespace;
    Elf32LinkScope scope;
    std::vector<std::size_t> newly_loaded;
};

class LinkError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// API19 linker address of a defined symbol: st_value + load_bias for every
// section (SHN_ABS included); host-bound addresses are returned unchanged.
[[nodiscard]] memory::GuestAddress Elf32SymbolRuntimeAddress(const Elf32LinkModule& module, const Elf32Symbol& symbol);

[[nodiscard]] Elf32LinkNamespace BuildElf32LinkNamespace(
    std::string_view root_name, std::span<const Elf32LinkModule> modules);
[[nodiscard]] Elf32LinkNamespaceExtension ExtendElf32LinkNamespace(
    const Elf32LinkNamespace& link_namespace, std::string_view root_name,
    std::span<const Elf32LinkModule> new_modules);
[[nodiscard]] Elf32SymbolLocation LookupElf32GlobalSymbol(const Elf32LinkNamespace& link_namespace,
                                                          std::string_view name);
[[nodiscard]] Elf32SymbolLocation LookupElf32Symbol(
    const Elf32LinkNamespace& link_namespace, std::string_view name);
[[nodiscard]] Elf32SymbolLocation LookupElf32Symbol(
    const Elf32LinkNamespace& link_namespace, const Elf32LinkScope& scope,
    std::string_view name,
    std::optional<std::string_view> version = std::nullopt,
    std::optional<std::string_view> dependency = std::nullopt);
// With a relocation table, only non-NONE references are resolved. nullptr
// retains the explicit all-symbol diagnostic mode.
[[nodiscard]] Elf32ResolvedSymbols ResolveElf32Symbols(const Elf32LinkNamespace& link_namespace,
                                                       std::size_t module_index,
                                                       const Elf32RelocationTable* relocations = nullptr);
[[nodiscard]] Elf32ResolvedSymbols ResolveElf32Symbols(const Elf32LinkNamespace& link_namespace,
                                                       const Elf32LinkScope& scope, std::size_t module_index,
                                                       const Elf32RelocationTable* relocations = nullptr);

}  // namespace ogplay::loader
