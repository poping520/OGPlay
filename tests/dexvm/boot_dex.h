#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <vector>

#include "ogplay/loader/apk.h"
#include "ogplay/runtime/dexvm/class_linker.h"
#include "ogplay/runtime/integration/dexvm_android.h"

namespace ogplay::test {
inline hal::HostReadMapping OwnedMapping(std::vector<std::byte> bytes) {
    auto owner = std::make_shared<const std::vector<std::byte>>(std::move(bytes));
    return {owner, *owner};
}

inline hal::HostReadMapping OwnedMapping(std::shared_ptr<const std::vector<std::byte>> owner) {
    return {owner, *owner};
}

// The payload's bootdex.jar, parsed once per test binary.
inline const std::vector<runtime::BootClasspathJar>& BootClasspathJars() {
    static const auto jars = [] {
        auto result =
            runtime::ReadBootClasspath(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/android/19/framework");
        for (auto& jar : result)
            jar.archive = loader::ParseApkArchive(jar.bytes.bytes);
        return result;
    }();
    return jars;
}

// Boot classpath DEX files in classpath order.
inline std::vector<runtime::dexvm::DexFileBytes> ReadBootDex() {
    return runtime::BootClasspathDexFiles(BootClasspathJars());
}

// Read the source JAR DEX using the payload manifest.
std::vector<std::uint8_t> ReadBootDexFromSource(std::string_view source);

std::vector<std::byte> ReadTestSystemFont(std::string_view name);

inline void BindBootDexArchive(runtime::DexVmAndroidContext& context) {
    context.framework_resource_apk =
        std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/android/19/framework/framework-res.apk";
    context.icu_common_data = std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/android/19/icu/icudt51l.dat";
    context.boot_classpath = BootClasspathJars();
    context.system_font_source = ReadTestSystemFont;
}

// Fill absent Android declarations using the production catalog. Existing test
// declarations remain explicit overrides; callers install Core first.
void MountResourceFixture(runtime::DexVmAndroidContext& context, runtime::dexvm::Interpreter& vm);
// Explicit facts for VMs that do not start guest Bionic and ICU.
runtime::dexvm::CoreIntrinsicServices CoreBootFixtureServices(runtime::dexvm::CoreIntrinsicServices services = {});
void BindCoreBootFixtureFacts(runtime::dexvm::CoreIntrinsicServices& services);
void BindBootDexPlatformNatives(runtime::dexvm::DexClassLinker& linker);
// View constructors now call Context.getResources. UI fixtures must supply
// attached wrappers, just as the production Activity driver does.
runtime::dexvm::VmObjectRef MakeRomAppContext(runtime::dexvm::Interpreter& vm,
                                              const std::shared_ptr<runtime::DexVmAndroidContext>& context);
void AttachViewTestContext(runtime::dexvm::Interpreter& vm, runtime::dexvm::VmObjectRef owner,
                           const std::shared_ptr<runtime::DexVmAndroidContext>& context);

inline void RegisterBootDex(runtime::dexvm::DexClassLinker& linker) {
    BindBootDexPlatformNatives(linker);
    for (auto& dex : ReadBootDex())
        linker.RegisterBootDex(std::move(dex));
}
}  // namespace ogplay::test
