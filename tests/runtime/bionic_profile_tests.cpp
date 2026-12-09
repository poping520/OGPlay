#include <set>
#include <limits>
#include "runtime/boundary/core/boundary_thunk_arena.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/bionic/guest_symbol_override.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/modules/module_catalog.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"

namespace {

[[nodiscard]] ogplay::loader::Elf32Symbol Symbol(
    std::string name, const std::uint32_t value, const std::uint8_t binding,
    const std::uint16_t section) {
    return {std::move(name), ogplay::memory::GuestAddress{value}, 4, binding,
            2, 0, section};
}

[[nodiscard]] ogplay::loader::Elf32LinkModule Module(
    std::string name, const std::uint32_t bias,
    std::vector<std::string> needed,
    std::vector<ogplay::loader::Elf32Symbol> symbols) {
    ogplay::loader::Elf32LinkModule module;
    module.name = std::move(name);
    module.load_bias = ogplay::memory::GuestAddress{bias};
    module.dynamic.needed = std::move(needed);
    module.dynamic.soname = module.name;
    module.symbols.symbols.push_back(Symbol("", 0, 0, 0));
    for (auto& symbol : symbols) {
        module.symbols.symbols.push_back(std::move(symbol));
    }
    return module;
}

}  // namespace

TEST_CASE("Bionic profiles select only API 19 22 and 23") {
    const auto& api19 = ogplay::runtime::SelectBionicProfile(19);
    const auto& api22 = ogplay::runtime::SelectBionicProfile(22);
    const auto& api23 = ogplay::runtime::SelectBionicProfile(23);
    CHECK(api19.api == ogplay::runtime::AndroidApi::api19);
    CHECK(api19.android_release == "4.4");
    CHECK(api19.data_directory == "android/19");
    CHECK(api22.api == ogplay::runtime::AndroidApi::api22);
    CHECK(api22.data_directory == "android/22");
    CHECK(api23.api == ogplay::runtime::AndroidApi::api23);
    CHECK(api23.data_directory == "android/23");
    CHECK(api19.guest_libraries.size() == 6);
    CHECK(std::find(api19.guest_libraries.begin(), api19.guest_libraries.end(),
                    "libssl.so") != api19.guest_libraries.end());
    CHECK(ogplay::runtime::AndroidBoundaryCatalog(api19.api).Modules().size() == 8);
    CHECK_THROWS_AS(static_cast<void>(ogplay::runtime::SelectBionicProfile(21)),
                    ogplay::runtime::BionicProfileError);
}

TEST_CASE("Bionic routing separates guest intercept and HLE boundary symbols") {
    const auto& profile = ogplay::runtime::SelectBionicProfile(19);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "libc.so", "snprintf") ==
          ogplay::runtime::BionicSymbolRoute::guest_execution);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "libc.so", "memcpy") ==
          ogplay::runtime::BionicSymbolRoute::host_intercept);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "libdl.so", "dlopen") ==
          ogplay::runtime::BionicSymbolRoute::host_intercept);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "libc.so",
                                             "pthread_create") ==
          ogplay::runtime::BionicSymbolRoute::guest_execution);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "libEGL.so", "eglSwapBuffers") ==
          ogplay::runtime::BionicSymbolRoute::host_boundary);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "liblog.so",
                                             "__android_log_write") ==
          ogplay::runtime::BionicSymbolRoute::host_boundary);
    CHECK(ogplay::runtime::RouteBionicSymbol(profile, "libOpenSLES.so",
                                             "slCreateEngine") ==
          ogplay::runtime::BionicSymbolRoute::host_boundary);
    const auto* open_sles = ogplay::runtime::AndroidBoundaryCatalog(profile.api)
                                .FindModule("libOpenSLES.so");
    REQUIRE(open_sles != nullptr);
    CHECK(std::count_if(open_sles->exports.begin(), open_sles->exports.end(),
                        [](const auto& export_) {
                            return export_.kind ==
                                   ogplay::runtime::BoundaryExportKind::public_data;
                        }) == static_cast<std::ptrdiff_t>(
                                  ogplay::runtime::OpenSlesIids().size()));
    CHECK(ogplay::runtime::AndroidBoundaryCatalog(profile.api)
              .FindModule("libc.so") == nullptr);
    std::set<std::pair<std::string_view, std::string_view>> overrides;
    for (const auto& entry : ogplay::runtime::GuestSymbolOverrides()) {
        CHECK(overrides.emplace(entry.library, entry.symbol).second);
        CHECK(ogplay::runtime::RouteBionicSymbol(profile, entry.library, entry.symbol) ==
              ogplay::runtime::BionicSymbolRoute::host_intercept);
    }
    CHECK_THROWS_AS(static_cast<void>(ogplay::runtime::RouteBionicSymbol(
                        profile, "libc.so", "")),
                    ogplay::runtime::BionicProfileError);
}

TEST_CASE("Boundary catalog filters inactive modules and exports across APIs") {
    using namespace ogplay::runtime;
    static constexpr std::array exports{
        BoundaryExportDefinition{"always", 7U, 0U, {}},
        BoundaryExportDefinition{"since22", 11U, 1U,
                                 {AndroidApi::api22, AndroidApi::api23}},
    };
    static constexpr std::array modules{
        BoundaryModuleDefinition{"libactive.so", {}, exports},
        BoundaryModuleDefinition{"libsince23.so",
                                 {AndroidApi::api23, AndroidApi::api23},
                                 exports},
    };
    static constexpr std::array aliases{
        BoundaryLibraryAliasDefinition{"libalias.so", "libactive.so", {AndroidApi::api22, AndroidApi::api23}}};
    const BoundaryCatalog api19(AndroidApi::api19, modules, aliases);
    REQUIRE(api19.Modules().size() == 1U);
    CHECK(api19.Modules()[0].exports.size() == 1U);
    CHECK(api19.Modules()[0].exports[0].local_id == 7U);
    CHECK(api19.SlotCount() == 1U);
    CHECK(api19.Aliases().empty());
    CHECK(api19.FindModule("libalias.so") == nullptr);

    const BoundaryCatalog api22(AndroidApi::api22, modules, aliases);
    REQUIRE(api22.Modules().size() == 1U);
    CHECK(api22.Modules()[0].exports.size() == 2U);
    CHECK(api22.Modules()[0].exports[1].local_id == 11U);
    CHECK(api22.FindModule("libalias.so") == api22.FindModule("libactive.so"));
    CHECK(api22.Aliases().size() == 1U);
    CHECK(api22.SlotCount() == 2U);

    const BoundaryCatalog api23(AndroidApi::api23, modules, aliases);
    CHECK(api23.Modules().size() == 2U);
    CHECK(api23.SlotCount() == 4U);
}

TEST_CASE("Boundary catalog rejects duplicate conflicting and missing-target library aliases") {
    using namespace ogplay::runtime;
    static constexpr std::array<BoundaryExportDefinition, 0> exports{};
    static constexpr std::array modules{BoundaryModuleDefinition{"libtarget.so", {}, exports}};
    for (const auto& aliases : {std::vector<BoundaryLibraryAliasDefinition>{{"libalias.so", "libmissing.so", {}}},
                                std::vector<BoundaryLibraryAliasDefinition>{{"libtarget.so", "libtarget.so", {}}},
                                std::vector<BoundaryLibraryAliasDefinition>{{"libalias.so", "libtarget.so", {}},
                                                                            {"libalias.so", "libtarget.so", {}}},
                                std::vector<BoundaryLibraryAliasDefinition>{{"libalias.so", "libtarget.so", {}},
                                                                            {"libchain.so", "libalias.so", {}}}}) {
        CHECK_THROWS_AS(BoundaryCatalog(AndroidApi::api19, modules, aliases), std::logic_error);
    }
}

TEST_CASE("Boundary GLESv3 library alias shares GLESv2 exports and slots across APIs") {
    using namespace ogplay::runtime;
    for (const auto api : {AndroidApi::api19, AndroidApi::api22, AndroidApi::api23}) {
        CAPTURE(api);
        const auto& catalog = AndroidBoundaryCatalog(api);
        REQUIRE(catalog.Aliases().size() == 1U);
        CHECK(catalog.FindModule("libGLESv3.so") == catalog.FindModule("libGLESv2.so"));
        CHECK(IsAndroidBoundaryLibrary(api, "libGLESv3.so"));
        std::uint32_t slots{};
        for (const auto& module : catalog.Modules()) {
            CHECK(module.soname != "libGLESv3.so");
            for (const auto& symbol : module.exports)
                if (symbol.kind != BoundaryExportKind::public_data) ++slots;
        }
        CHECK(catalog.Modules().size() == (api == AndroidApi::api19 ? 8U : 7U));
        CHECK(catalog.SlotCount() == slots);
        const auto symbols = detail::BuildAndroidBoundarySymbols(api);
        const BionicHleSymbolProvider provider(symbols, api);
        const auto exports = provider.Exports("libGLESv3.so");
        const auto target = provider.Exports("libGLESv2.so");
        REQUIRE(exports.size() == target.size());
        for (std::size_t i = 0; i < exports.size(); ++i) {
            CHECK(exports[i].address == target[i].address);
            CHECK(exports[i].symbol == target[i].symbol);
        }
        for (const auto* name : {"glGetString", "glGetStringi"}) {
            const auto address = provider.Lookup("libGLESv3.so", name);
            REQUIRE(address);
            CHECK(address == provider.Lookup("libGLESv2.so", name));
            CHECK(provider.Resolve(address->Value())->module == "libGLESv2.so");
        }
    }
}

TEST_CASE("export-less Virtual SO remains active without publishing handlers") {
    using namespace ogplay::runtime;
    static constexpr std::array<BoundaryExportDefinition, 0> no_exports{};
    static constexpr std::array definitions{
        BoundaryModuleDefinition{"libempty.so", {}, no_exports}};
    const BoundaryCatalog catalog(AndroidApi::api19, definitions);
    REQUIRE(catalog.Modules().size() == 1U);
    CHECK(catalog.FindModule("libempty.so") != nullptr);
    CHECK(catalog.Modules()[0].exports.empty());
    CHECK(catalog.SlotCount() == 0U);
}

TEST_CASE("Boundary catalog data exports preserve addresses without callable slots") {
    using namespace ogplay::runtime;
    static constexpr std::array exports{
        BoundaryExportDefinition{"global", 0U, 0U, {},
                                 BoundaryExportKind::public_data,
                                 ogplay::memory::GuestAddress{0x71502000U}, 16U},
        BoundaryExportDefinition{"call", 9U, 2U}};
    static constexpr std::array modules{
        BoundaryModuleDefinition{"libmixed.so", {}, exports}};
    const BoundaryCatalog catalog(AndroidApi::api19, modules);
    REQUIRE(catalog.Modules().size() == 1U);
    REQUIRE(catalog.Modules()[0].exports.size() == 2U);
    CHECK(catalog.SlotCount() == 1U);
    CHECK(catalog.Modules()[0].exports[0].address ==
          ogplay::memory::GuestAddress{0x71502000U});
    CHECK(catalog.Modules()[0].exports[0].size == 16U);
    CHECK(catalog.Modules()[0].exports[1].address ==
          ogplay::memory::GuestAddress{ogplay::runtime::kBionicHleThunkBegin + 1U});
}

TEST_CASE("libOpenSLES Virtual SO publishes AOSP public ELF surface") {
    const auto& profile = ogplay::runtime::SelectBionicProfile(19);
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols();
    const ogplay::runtime::BionicHleSymbolProvider hle(symbols);
    const std::vector modules{
        Module("app.so", 0x10000000U, {"libOpenSLES.so"}, {})};
    const auto link_namespace = ogplay::runtime::BuildBionicLinkNamespace(
        profile, "app.so", modules, hle);
    REQUIRE(link_namespace.modules.size() == 2U);
    CHECK(link_namespace.modules[1].dynamic.soname == "libOpenSLES.so");
    REQUIRE(link_namespace.modules[1].symbols.symbols.size() ==
            ogplay::runtime::OpenSlesIids().size() + 4U);
    CHECK(link_namespace.modules[1].symbols.symbols[0].name.empty());
    const auto object = std::find_if(
        link_namespace.modules[1].symbols.symbols.begin(),
        link_namespace.modules[1].symbols.symbols.end(), [](const auto& symbol) {
            return symbol.name == "SL_IID_OBJECT";
        });
    REQUIRE(object != link_namespace.modules[1].symbols.symbols.end());
    const auto object_iid = std::find_if(
        ogplay::runtime::OpenSlesIids().begin(),
        ogplay::runtime::OpenSlesIids().end(), [](const auto& iid) {
            return iid.name == "SL_IID_OBJECT";
        });
    REQUIRE(object_iid != ogplay::runtime::OpenSlesIids().end());
    CHECK(object->value == object_iid->variable_address);
    CHECK(object->size == 4U);
    CHECK(object->type == 1U);

    const std::vector importing_modules{Module(
        "importer.so", 0x11000000U, {"libOpenSLES.so"},
        {Symbol("slCreateEngine", 0, 1, 0)})};
    const auto importing_namespace =
        ogplay::runtime::BuildBionicLinkNamespace(
            profile, "importer.so", importing_modules, hle);
    CHECK_NOTHROW(
        static_cast<void>(ogplay::loader::ResolveElf32Symbols(
            importing_namespace, 0)));
}

TEST_CASE("Bionic memory intercepts preserve libc behavior") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress page{0x10000U};
    memory.Map({page, memory.PageSize() * 2U},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    const std::array source{std::byte{'a'}, std::byte{'b'}, std::byte{'c'},
                            std::byte{}};
    memory.Write(page, source);
    CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(
              memory, {"memcpy", {page.Add(32).Value(), page.Value(), 4, 0},
                       41}) == page.Add(32).Value());
    CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(
              memory, {"strlen", {page.Add(32).Value(), 0, 0, 0}, 41}) == 3);
    CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(
              memory, {"memcmp", {page.Value(), page.Add(32).Value(), 4, 0},
                       41}) == 0);
    CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(
              memory, {"memset", {page.Add(33).Value(), 'x', 2, 0}, 41}) ==
          page.Add(33).Value());
    CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(
              memory, {"memmove", {page.Add(1).Value(), page.Value(), 3, 0},
                       41}) == page.Add(1).Value());
    std::array<std::byte, 4> moved{};
    memory.Read(page, moved);
    CHECK(moved == std::array{std::byte{'a'}, std::byte{'a'},
                              std::byte{'b'}, std::byte{'c'}});
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::runtime::ExecuteBionicMemoryIntercept(
            memory, {"strcmp", {page.Value(), page.Value(), 0, 0}, 41})),
        ogplay::runtime::BionicProfileError);
}

TEST_CASE("Bionic strlen intercept is unbounded until unmapped memory") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress base{0x100000U};
    constexpr std::uint32_t kBytes = 2U * 1024U * 1024U;
    memory.Map({base, kBytes}, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::vector<std::byte> text(kBytes, std::byte{'x'});
    memory.Write(base, text);
    const auto length = kBytes - 8U;
    memory.Write8(base.Add(length), 0);
    CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(memory, {"strlen", {base.Value(), 0, 0, 0}, 41}) == length);

    memory.Write8(base.Add(length), 'x');
    CHECK_THROWS_AS(static_cast<void>(
                        ogplay::runtime::ExecuteBionicMemoryIntercept(memory, {"strlen", {base.Value(), 0, 0, 0}, 41})),
                    ogplay::memory::MemoryFault);
}

TEST_CASE("Bionic memcpy intercept meets the M2 throughput floor") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress source{0x10000U};
    constexpr std::uint32_t kBytes = 1024U * 1024U;
    const ogplay::memory::GuestAddress destination{0x200000U};
    memory.Map({source, kBytes}, ogplay::memory::PageProtection::read |
                                     ogplay::memory::PageProtection::write);
    memory.Map({destination, kBytes},
               ogplay::memory::PageProtection::read |
                   ogplay::memory::PageProtection::write);
    const auto start = std::chrono::steady_clock::now();
    constexpr std::uint32_t kIterations = 8;
    for (std::uint32_t index = 0; index < kIterations; ++index) {
        CHECK(ogplay::runtime::ExecuteBionicMemoryIntercept(
                  memory, {"memcpy", {destination.Value(), source.Value(),
                                       kBytes, 0}, 51}) ==
              destination.Value());
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto seconds = std::chrono::duration<double>(elapsed).count();
    const auto mebibytes_per_second =
        static_cast<double>(kIterations) / seconds;
    INFO("Bionic memcpy intercept MiB/s: " << mebibytes_per_second);
    CHECK(mebibytes_per_second >= 4.0);
}

TEST_CASE("Bionic link namespace combines guest libraries and observable HLE thunks") {
    const auto& profile = ogplay::runtime::SelectBionicProfile(19);
    const std::vector hle_bindings{
        ogplay::runtime::BionicHleSymbol{
            "libc.so", "memcpy", ogplay::memory::GuestAddress{0x70000101}},
        ogplay::runtime::BionicHleSymbol{
            "liblog.so", "__android_log_write",
            ogplay::memory::GuestAddress{0x70000200}},
    };
    const ogplay::runtime::BionicHleSymbolProvider hle(hle_bindings);
    const std::vector modules{
        Module("app.so", 0x10000000, {"libc.so", "liblog.so"},
               {Symbol("memcpy", 0, 1, 0), Symbol("snprintf", 0, 1, 0),
                Symbol("__android_log_write", 0, 1, 0)}),
        Module("libc.so", 0x18000000, {},
               {Symbol("memcpy", 0x100, 1, 1),
                Symbol("snprintf", 0x200, 1, 1)}),
    };

    const auto link_namespace = ogplay::runtime::BuildBionicLinkNamespace(
        profile, "app.so", modules, hle);
    CHECK(link_namespace.load_order ==
          std::vector<std::size_t>{1, 2, 0});
    CHECK(link_namespace.lookup_scope ==
          std::vector<std::size_t>{0, 1, 2});

    const auto resolved =
        ogplay::loader::ResolveElf32Symbols(link_namespace, 0);
    REQUIRE(resolved.values[1].has_value());
    CHECK(*resolved.values[1] == ogplay::memory::GuestAddress{0x70000101});
    REQUIRE(resolved.values[2].has_value());
    CHECK(*resolved.values[2] == ogplay::memory::GuestAddress{0x18000200});
    REQUIRE(resolved.values[3].has_value());
    CHECK(*resolved.values[3] == ogplay::memory::GuestAddress{0x70000200});

    const auto symbolized = hle.Resolve(0x70000200);
    REQUIRE(symbolized.has_value());
    CHECK(symbolized->module == "liblog.so");
    CHECK(symbolized->symbol == "__android_log_write");
    CHECK(symbolized->source_hint == "hle");
}

TEST_CASE("Bionic HLE default lookup crosses sealed module boundaries") {
    const std::vector hle_bindings{
        ogplay::runtime::BionicHleSymbol{
            "libGLESv1_CM.so", "glVertexPointer",
            ogplay::memory::GuestAddress{0x70000401U}},
        ogplay::runtime::BionicHleSymbol{
            "libGLESv2.so", "glCreateShader",
            ogplay::memory::GuestAddress{0x70000405U}},
        ogplay::runtime::BionicHleSymbol{
            "libEGL.so", "eglGetProcAddress",
            ogplay::memory::GuestAddress{0x70000409U}},
    };
    const ogplay::runtime::BionicHleSymbolProvider hle(hle_bindings);

    const auto shader = hle.LookupAny("glCreateShader");
    REQUIRE(shader.has_value());
    CHECK(*shader == ogplay::memory::GuestAddress{0x70000405U});
    const auto entry_point = hle.LookupAny("eglGetProcAddress");
    REQUIRE(entry_point.has_value());
    CHECK(*entry_point == ogplay::memory::GuestAddress{0x70000409U});
    CHECK_FALSE(hle.LookupAny("glCompileShader").has_value());

    CHECK_FALSE(hle.Lookup("libGLESv1_CM.so", "glCreateShader").has_value());
    const auto scoped = hle.Lookup("libGLESv1_CM.so", "glVertexPointer");
    REQUIRE(scoped.has_value());
    CHECK(*scoped == ogplay::memory::GuestAddress{0x70000401U});
}

TEST_CASE("Bionic libdl service exports replace guest linker stubs") {
    const auto& profile = ogplay::runtime::SelectBionicProfile(19);
    const std::vector hle_bindings{
        ogplay::runtime::BionicHleSymbol{
            "libdl.so", "dlopen",
            ogplay::memory::GuestAddress{0x70000301U}},
        ogplay::runtime::BionicHleSymbol{
            "libdl.so", "dlsym",
            ogplay::memory::GuestAddress{0x70000305U}},
    };
    const ogplay::runtime::BionicHleSymbolProvider hle(hle_bindings);
    const std::vector modules{
        Module("app.so", 0x10000000U, {"libdl.so"},
               {Symbol("dlopen", 0U, 1U, 0U),
                Symbol("dlsym", 0U, 1U, 0U)}),
        Module("libdl.so", 0x18000000U, {},
               {Symbol("dlopen", 0x100U, 1U, 1U),
                Symbol("dlsym", 0x104U, 1U, 1U)}),
    };

    const auto link_namespace = ogplay::runtime::BuildBionicLinkNamespace(
        profile, "app.so", modules, hle);
    const auto resolved =
        ogplay::loader::ResolveElf32Symbols(link_namespace, 0U);
    REQUIRE(resolved.values[1].has_value());
    REQUIRE(resolved.values[2].has_value());
    CHECK(*resolved.values[1] ==
          ogplay::memory::GuestAddress{0x70000301U});
    CHECK(*resolved.values[2] ==
          ogplay::memory::GuestAddress{0x70000305U});
}

TEST_CASE("Bionic namespace rejects invalid thunks and unresolved boundaries") {
    const auto& profile = ogplay::runtime::SelectBionicProfile(23);
    SUBCASE("thunk address outside reserved range") {
        const std::vector symbols{ogplay::runtime::BionicHleSymbol{
            "liblog.so", "__android_log_write",
            ogplay::memory::GuestAddress{0x60000000}}};
        CHECK_THROWS_AS(
            static_cast<void>(ogplay::runtime::BionicHleSymbolProvider(symbols)),
            ogplay::runtime::BionicProfileError);
    }
    SUBCASE("guest supplies a host boundary library") {
        const ogplay::runtime::BionicHleSymbolProvider hle(
            std::span<const ogplay::runtime::BionicHleSymbol>{});
        const std::vector modules{
            Module("app.so", 0x10000000, {"liblog.so"}, {}),
            Module("liblog.so", 0x18000000, {}, {})};
        CHECK_THROWS_AS(static_cast<void>(
                            ogplay::runtime::BuildBionicLinkNamespace(
                                profile, "app.so", modules, hle)),
                        ogplay::runtime::BionicProfileError);
    }
    SUBCASE("unregistered boundary symbol remains unresolved") {
        const ogplay::runtime::BionicHleSymbolProvider hle(
            std::span<const ogplay::runtime::BionicHleSymbol>{});
        const std::vector modules{Module(
            "app.so", 0x10000000, {"liblog.so"},
            {Symbol("__android_log_write", 0, 1, 0)})};
        const auto link_namespace = ogplay::runtime::BuildBionicLinkNamespace(
            profile, "app.so", modules, hle);
        CHECK_THROWS_AS(static_cast<void>(
                            ogplay::loader::ResolveElf32Symbols(link_namespace, 0)),
                        ogplay::loader::LinkError);
    }
}

TEST_CASE("Bionic virtual SO publishes complete exports for late imports") {
    const auto& profile = ogplay::runtime::SelectBionicProfile(19);
    const std::vector hle_bindings{
        ogplay::runtime::BionicHleSymbol{
            "liblog.so", "__android_log_write",
            ogplay::memory::GuestAddress{0x70000201U}},
        ogplay::runtime::BionicHleSymbol{
            "liblog.so", "__android_log_print",
            ogplay::memory::GuestAddress{0x70000205U}},
    };
    const ogplay::runtime::BionicHleSymbolProvider hle(hle_bindings);
    const std::vector initial{Module(
        "app.so", 0x10000000U, {"liblog.so"},
        {Symbol("__android_log_write", 0, 1, 0)})};
    const auto base = ogplay::runtime::BuildBionicLinkNamespace(
        profile, "app.so", initial, hle);
    REQUIRE(base.modules.size() == 2);
    CHECK(base.modules[1].symbols.symbols.size() == 3);

    const std::vector plugin{Module(
        "plugin.so", 0x11000000U, {"liblog.so"},
        {Symbol("__android_log_print", 0, 1, 0)})};
    const auto extension = ogplay::runtime::ExtendBionicLinkNamespace(
        profile, base, "plugin.so", plugin, hle);
    CHECK(extension.link_namespace.modules.size() == 3);
    const auto resolved = ogplay::loader::ResolveElf32Symbols(
        extension.link_namespace, extension.scope, 2);
    REQUIRE(resolved.values[1].has_value());
    CHECK(*resolved.values[1] == ogplay::memory::GuestAddress{0x70000205U});
}

TEST_CASE("DVM271 production thunk mappings cannot overlap fixed boundary data") {
    using namespace ogplay::runtime;
    for (const auto api : {AndroidApi::api19, AndroidApi::api22, AndroidApi::api23}) {
        const auto& catalog = AndroidBoundaryCatalog(api);
        CAPTURE(static_cast<int>(api));
        const auto symbols = detail::BuildAndroidBoundarySymbols(api);
        const auto descriptors = detail::BuildAndroidBoundaryDescriptors(symbols);
        const auto slot_count = descriptors.size();
        CAPTURE(slot_count);
        CHECK(slot_count >= catalog.SlotCount());
        CHECK(slot_count > 1024U);
        ogplay::memory::AddressSpace memory;
        BoundaryThunkArena arena(memory);
        arena.Map(slot_count);
        const auto mappings = memory.DescribeMappings();
        REQUIRE(mappings.size() == 1U);
        const auto actual = mappings.front().range;
        CHECK(actual.Start().Value() == kBionicHleThunkBegin);
        CHECK(actual.Size() == ((slot_count * 4U + memory.PageSize() - 1U) / memory.PageSize()) * memory.PageSize());
        // Keep at least one whole extra mapped page, beyond catalog growth today.
        CHECK(actual.EndExclusive() + memory.PageSize() <= kBionicHleThunkEnd);
        for (const auto& fixed : kBoundaryFixedRegions) {
            CHECK_FALSE(actual.Overlaps(fixed));
            CHECK_NOTHROW(
                memory.Map(fixed, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write));
        }
    }
}

TEST_CASE("DVM271 oversized thunk arenas and catalogs fail before mapping or address wrap") {
    using namespace ogplay::runtime;
    ogplay::memory::AddressSpace memory;
    BoundaryThunkArena arena(memory);
    for (const auto slots : {std::size_t{kBoundaryThunkCapacity} + 1U, std::numeric_limits<std::size_t>::max()}) {
        CHECK_THROWS_AS(arena.Map(slots), std::length_error);
        CHECK_FALSE(arena.IsMapped());
        CHECK(memory.DescribeMappings().empty());
    }
    // The exact limit is usable, including the last slot, and cannot touch data.
    arena.Map(kBoundaryThunkCapacity);
    CHECK(arena.DecodeSlot(kBionicHleThunkEnd - 4U) == kBoundaryThunkCapacity - 1U);
    CHECK(BoundaryThunkArena::SlotForAddress(kBionicHleThunkEnd) == BoundaryThunkArena::InvalidSlot());
    CHECK_NOTHROW(memory.Map(kBoundaryGles1Strings, ogplay::memory::PageProtection::read));

    std::vector<std::string> names;
    names.reserve(kBoundaryThunkCapacity + 1U);
    for (std::uint32_t i = 0; i <= kBoundaryThunkCapacity; ++i)
        names.push_back("overflow_" + std::to_string(i));
    std::vector<BoundaryExportDefinition> exports;
    for (std::uint32_t i = 0; i <= kBoundaryThunkCapacity; ++i)
        exports.push_back({names[i], static_cast<std::uint16_t>(i)});
    const std::array definitions{BoundaryModuleDefinition{"overflow.so", {}, exports}};
    CHECK_THROWS_AS(BoundaryCatalog(AndroidApi::api19, definitions), std::length_error);
}

TEST_CASE("Bionic namespace extension accepts a virtual root and reuses existing modules") {
    using namespace ogplay;
    const auto& profile = runtime::SelectBionicProfile(19);
    const auto symbols = runtime::detail::BuildAndroidBoundarySymbols();
    const runtime::BionicHleSymbolProvider provider(symbols);
    const std::vector initial{Module("libc.so", 0x10000000U, {}, {})};
    const auto base = runtime::BuildBionicLinkNamespace(profile, "libc.so", initial, provider);
    const auto first = runtime::ExtendBionicLinkNamespace(profile, base, "libOpenSLES.so", {}, provider);
    REQUIRE(first.link_namespace.modules.size() == base.modules.size() + 1U);
    const auto index = first.scope.root_module;
    CHECK(first.link_namespace.modules[index].name == "libOpenSLES.so");
    CHECK(first.link_namespace.modules[index].load_ranges.empty());
    CHECK(loader::LookupElf32Symbol(first.link_namespace, first.scope, "slCreateEngine").address ==
          *provider.Lookup("libOpenSLES.so", "slCreateEngine"));
    const auto repeated =
        runtime::ExtendBionicLinkNamespace(profile, first.link_namespace, "libOpenSLES.so", {}, provider);
    CHECK(repeated.scope.root_module == index);
    CHECK(repeated.link_namespace.modules.size() == first.link_namespace.modules.size());
    const std::vector consumer{Module("libuse.so", 0x11000000U, {"libOpenSLES.so"}, {})};
    const auto dependency =
        runtime::ExtendBionicLinkNamespace(profile, first.link_namespace, "libuse.so", consumer, provider);
    CHECK(dependency.link_namespace.modules.size() == first.link_namespace.modules.size() + 1U);
    CHECK(std::ranges::count(dependency.link_namespace.modules, "libOpenSLES.so", &loader::Elf32LinkModule::name) == 1);
    const auto reverse = runtime::ExtendBionicLinkNamespace(profile, base, "libuse.so", consumer, provider);
    const auto explicit_root =
        runtime::ExtendBionicLinkNamespace(profile, reverse.link_namespace, "libOpenSLES.so", {}, provider);
    CHECK(explicit_root.link_namespace.modules.size() == reverse.link_namespace.modules.size());
}
