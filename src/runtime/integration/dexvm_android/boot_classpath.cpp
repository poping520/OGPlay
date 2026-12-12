#include "ogplay/runtime/integration/dexvm_android.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace ogplay::runtime {
namespace {
bool HasEntry(const loader::ApkArchive& archive, const std::string_view name) {
    return std::any_of(archive.entries.begin(), archive.entries.end(),
                       [name](const loader::ApkEntry& entry) { return entry.name == name; });
}
}  // namespace

std::vector<BootClasspathJar> ReadBootClasspath(const std::filesystem::path& framework_directory) {
    const auto path = framework_directory / kBootClasspathJar;
    std::vector<BootClasspathJar> jars(1);
    auto& jar = jars.front();
    jar.guest_path = std::string(kBootClasspathDirectory) + std::string(kBootClasspathJar);
    try {
        jar.bytes = hal::OpenHostReadFile(path)->Map();
        if (jar.bytes.bytes.empty()) throw std::runtime_error("archive is empty");
    } catch (const std::exception& error) {
        throw std::runtime_error("boot classpath archive " + path.string() + ": " + error.what());
    }
    return jars;
}

std::shared_ptr<DexVmAndroidContext> AssembleAndroidContext(std::vector<BootClasspathJar> boot_classpath) {
    if (boot_classpath.empty()) throw std::runtime_error("boot classpath is empty");
    for (auto& jar : boot_classpath) {
        jar.archive = loader::ParseApkArchive(jar.bytes.bytes);
        if (!HasEntry(jar.archive, "classes.dex"))
            throw std::runtime_error("boot classpath archive has no classes.dex: " + jar.guest_path);
    }
    auto context = std::make_shared<DexVmAndroidContext>();
    context->boot_classpath = std::move(boot_classpath);
    return context;
}

std::vector<dexvm::DexFileBytes> BootClasspathDexFiles(const std::span<const BootClasspathJar> jars) {
    std::vector<dexvm::DexFileBytes> files;
    for (const auto& jar : jars) {
        for (std::size_t index = 1;; ++index) {
            const auto name = index == 1 ? std::string("classes.dex") : "classes" + std::to_string(index) + ".dex";
            if (!HasEntry(jar.archive, name)) break;
            const auto entry = std::find_if(jar.archive.entries.begin(), jar.archive.entries.end(),
                                            [&name](const auto& item) { return item.name == name; });
            if (entry->compression_method == 0) {
                const auto data = loader::ValidatedStoredApkEntryData(jar.bytes.bytes, *entry);
                files.emplace_back(jar.bytes.owner,
                                   std::span(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
            } else {
                const auto dex = loader::ReadApkEntry(jar.bytes.bytes, jar.archive, name);
                std::vector<std::uint8_t> bytes(dex.size());
                std::memcpy(bytes.data(), dex.data(), dex.size());
                files.emplace_back(std::move(bytes));
            }
        }
    }
    return files;
}

std::vector<std::vector<std::uint8_t>> ApplicationSecondaryDexFiles(const std::span<const std::byte> bytes,
                                                                    const loader::ApkArchive& archive) {
    std::vector<std::vector<std::uint8_t>> files;
    for (std::size_t index = 2;; ++index) {
        const auto name = "classes" + std::to_string(index) + ".dex";
        if (!HasEntry(archive, name)) break;
        try {
            const auto dex = loader::ReadApkEntry(bytes, archive, name);
            auto& data = files.emplace_back(dex.size());
            if (!dex.empty()) std::memcpy(data.data(), dex.data(), dex.size());
        } catch (const std::runtime_error& error) {
            throw std::runtime_error(name + ": " + error.what());
        }
    }
    return files;
}

}  // namespace ogplay::runtime
