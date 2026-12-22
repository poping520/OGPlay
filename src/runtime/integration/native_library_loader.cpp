#include "ogplay/runtime/integration/native_library_loader.h"
#include "ogplay/runtime/jni_guest/jni_guest_library_lifecycle.h"

#include "runtime/boundary/modules/module_catalog.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "ogplay/loader/elf.h"
#include "ogplay/base/byte_order.h"

namespace ogplay::runtime {
namespace {

constexpr std::string_view kSyntheticLibraryRoot = "/data/app-lib/";

[[nodiscard]] bool IsLibraryBasename(const std::string_view name) {
    return !name.empty() && name.ends_with(".so") && name.find('/') == std::string_view::npos &&
           name.find('\\') == std::string_view::npos;
}

[[nodiscard]] char FoldGuestAscii(const char value) {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

[[nodiscard]] std::string CanonicalGuestLibraryPath(const std::string_view path) {
    if (path.empty() || path.front() != '/') {
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                     "System.load requires an absolute guest path");
    }
    std::string result;
    std::size_t cursor = 1;
    while (cursor <= path.size()) {
        const auto end = path.find('/', cursor);
        const auto count = (end == std::string_view::npos ? path.size() : end) - cursor;
        const auto component = path.substr(cursor, count);
        if (component == "..") {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                         "System.load guest path traversal is forbidden");
        }
        if (!component.empty() && component != ".") {
            result.push_back('/');
            for (const auto character : component) {
                if (character == '\0' || character == '\\') {
                    throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                                 "System.load guest path contains an invalid character");
                }
                result.push_back(character);
            }
        }
        if (end == std::string_view::npos) break;
        cursor = end + 1U;
    }
    if (result.empty()) {
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                     "System.load guest path does not name a file");
    }
    return result;
}

[[nodiscard]] std::string GuestLibraryKey(const std::string_view path) {
    std::string key(path);
    std::transform(key.begin(), key.end(), key.begin(), FoldGuestAscii);
    return key;
}

[[nodiscard]] std::vector<std::byte> ReadGuestLibraryImage(VirtualFileSystem& filesystem, const std::string_view path) {
    VfsFileInfo info;
    try {
        info = filesystem.Stat(path);
    } catch (const VfsError& error) {
        throw NativeLibraryLoadError(error.ErrorNumber() == 2 ? NativeLibraryLoadErrorReason::library_not_found
                                                              : NativeLibraryLoadErrorReason::invalid_request,
                                     "guest native library is unavailable: " + std::string(path) + ": " + error.what());
    }
    if (info.is_directory || info.size > std::numeric_limits<std::size_t>::max()) {
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                     "guest native library path is not a readable file: " + std::string(path));
    }

    std::int32_t descriptor{};
    try {
        descriptor = filesystem.Open(path, {.read = true});
    } catch (const VfsError& error) {
        throw NativeLibraryLoadError(error.ErrorNumber() == 2 ? NativeLibraryLoadErrorReason::library_not_found
                                                              : NativeLibraryLoadErrorReason::invalid_request,
                                     "guest native library cannot be opened: " + std::string(path) + ": " +
                                         error.what());
    }

    std::vector<std::byte> result(static_cast<std::size_t>(info.size));
    std::size_t offset{};
    try {
        while (offset < result.size()) {
            const auto count = filesystem.Read(descriptor, std::span{result}.subspan(offset));
            if (count == 0U) break;
            offset += count;
        }
        filesystem.Close(descriptor);
    } catch (const std::exception& error) {
        try {
            filesystem.Close(descriptor);
        } catch (const std::exception&) {
        }
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::link_failure,
                                     "guest native library read failed: " + std::string(path) + ": " + error.what());
    }
    if (offset != result.size()) {
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::link_failure,
                                     "guest native library was truncated while reading: " + std::string(path));
    }
    return result;
}

// A file identity for ROM filesystem lookup, never an input to guest mapping.
// Only STN_UNDEF is present; actual exports belong to the sealed boundary.
[[nodiscard]] std::vector<std::byte> VirtualLibraryIdentityImage(const std::string_view soname) {
    constexpr std::uint32_t kDynamic = 0x80U;
    constexpr std::uint32_t kDynamicSize = 7U * 8U;
    constexpr std::uint32_t kHash = 0xc0U;
    constexpr std::uint32_t kSymbols = 0xd0U;
    constexpr std::uint32_t kStrings = 0xe0U;
    constexpr memory::GuestAddress kBase{0x10000U};
    const auto string_size = static_cast<std::uint32_t>(soname.size() + 2U);
    const auto file_size = kStrings + string_size;
    std::vector<std::byte> bytes(file_size);
    const auto put16 = [&](const std::size_t offset, const std::uint16_t value) {
        base::WriteLittleEndian(std::span{bytes}, offset, value);
    };
    const auto put32 = [&](const std::size_t offset, const std::uint32_t value) {
        base::WriteLittleEndian(std::span{bytes}, offset, value);
    };
    bytes[0] = std::byte{0x7f};
    bytes[1] = std::byte{'E'};
    bytes[2] = std::byte{'L'};
    bytes[3] = std::byte{'F'};
    bytes[4] = std::byte{1};  // ELFCLASS32
    bytes[5] = std::byte{1};  // ELFDATA2LSB
    bytes[6] = std::byte{1};  // EV_CURRENT
    put16(16, static_cast<std::uint16_t>(loader::Elf32ImageType::shared_object));
    put16(18, 40U);  // EM_ARM
    put32(20, 1U);
    put32(28, 52U);
    put32(36, 0x05000000U);  // ARM EABI5
    put16(40, 52U);
    put16(42, 32U);
    put16(44, 2U);
    const auto program = [&](const std::size_t offset, const std::uint32_t type, const std::uint32_t start,
                             const std::uint32_t size, const std::uint32_t alignment) {
        put32(offset, type);
        put32(offset + 4U, start);
        put32(offset + 8U, kBase.Add(start).Value());
        put32(offset + 16U, size);
        put32(offset + 20U, size);
        put32(offset + 24U, 4U);  // PF_R
        put32(offset + 28U, alignment);
    };
    program(52U, loader::kElfProgramLoad, 0U, file_size, 0x1000U);
    program(84U, loader::kElfProgramDynamic, kDynamic, kDynamicSize, 4U);
    const std::array<std::pair<std::int32_t, std::uint32_t>, 7> dynamic{{
        {loader::kElfDynamicStringTable, kBase.Add(kStrings).Value()},
        {loader::kElfDynamicStringTableSize, string_size},
        {loader::kElfDynamicSoname, 1U},
        {loader::kElfDynamicSymbolTable, kBase.Add(kSymbols).Value()},
        {loader::kElfDynamicSymbolEntrySize, 16U},
        {loader::kElfDynamicHash, kBase.Add(kHash).Value()},
        {loader::kElfDynamicNull, 0U},
    }};
    for (std::size_t index = 0; index < dynamic.size(); ++index) {
        put32(kDynamic + index * 8U, static_cast<std::uint32_t>(dynamic[index].first));
        put32(kDynamic + index * 8U + 4U, dynamic[index].second);
    }
    put32(kHash, 1U);  // One empty bucket and the null symbol's chain.
    put32(kHash + 4U, 1U);
    for (std::size_t index = 0; index < soname.size(); ++index) {
        bytes[kStrings + 1U + index] = static_cast<std::byte>(soname[index]);
    }
    return bytes;
}

[[nodiscard]] NativeLibraryLoadErrorReason ClassifyProcessFailure(const std::string_view message) {
    if (message.find("constructor") != std::string_view::npos ||
        message.find("guest invocation") != std::string_view::npos) {
        return NativeLibraryLoadErrorReason::constructor_failure;
    }
    if (message.find("required ELF module is unavailable") != std::string_view::npos ||
        message.find("strong ELF symbol is unresolved") != std::string_view::npos) {
        return NativeLibraryLoadErrorReason::unresolved_dependency;
    }
    return NativeLibraryLoadErrorReason::link_failure;
}

}  // namespace

NativeLibraryLoadError::NativeLibraryLoadError(const NativeLibraryLoadErrorReason reason, std::string message,
                                               const std::optional<JniObjectIdentity> pending)
    : std::runtime_error(std::move(message)), reason_(reason), pending_(pending) {}

NativeLibraryLoadErrorReason NativeLibraryLoadError::Reason() const noexcept {
    return reason_;
}

// Shared immutable source snapshot; the process owns the native callback even
// after the Java registry owner is destroyed. It contains no ClassLoader state.
class NativeLibrarySources final {
public:
    struct OwnedSystemLibrary final {
        std::string name;
        std::shared_ptr<const std::vector<std::byte>> image;
    };

    enum class LibraryKind { elf, virtual_so };

    struct ExplicitLibrary final {
        std::string canonical_path;
        std::string module_name;
        std::span<const std::byte> image;
        std::string diagnostic_name;
        bool require_soname_match{};
        std::shared_ptr<const std::vector<std::byte>> owned_image;
        LibraryKind kind{LibraryKind::elf};
    };

    struct ClosureModule final {
        std::string name;
        std::string guest_path;
        std::span<const std::byte> image;
        std::string diagnostic_name;
        bool require_soname_match{};
    };

    [[nodiscard]] bool IsBoundary(const std::string_view name) const {
        return boundary_api_.has_value() && IsAndroidBoundaryLibrary(*boundary_api_, name);
    }

    // System filenames follow the same ASCII case-insensitive identity as VFS,
    // but every result carries its source's spelling.
    [[nodiscard]] std::optional<ExplicitLibrary> FindSystemLibrary(const std::string_view name) const {
        const auto key = GuestLibraryKey(name);
        for (const auto& source : system_libraries_) {
            if (GuestLibraryKey(source.name) == key) {
                return ExplicitLibrary{"/system/lib/" + source.name, source.name, *source.image,
                                       "bundled " + source.name,     true,        {}};
            }
        }
        if (boundary_api_) {
            for (const auto& module : AndroidBoundaryCatalog(*boundary_api_).Modules()) {
                if (GuestLibraryKey(module.soname) == key) {
                    return ExplicitLibrary{"/system/lib/" + module.soname, module.soname, {}, module.soname, false, {},
                                           LibraryKind::virtual_so};
                }
            }
            for (const auto& alias : AndroidBoundaryCatalog(*boundary_api_).Aliases()) {
                if (GuestLibraryKey(alias.alias) == key) {
                    return ExplicitLibrary{"/system/lib/" + alias.alias, alias.alias, {}, alias.alias, false, {},
                                           LibraryKind::virtual_so};
                }
            }
        }
        return std::nullopt;
    }

    void PublishSystemLibraries(VirtualFileSystem& filesystem) const {
        std::vector<OwnedSystemLibrary> files;
        for (const auto& source : system_libraries_) {
            files.push_back(source);
        }
        if (boundary_api_) {
            for (const auto& module : AndroidBoundaryCatalog(*boundary_api_).Modules()) {
                files.push_back({module.soname, std::make_shared<const std::vector<std::byte>>(
                                                    VirtualLibraryIdentityImage(module.soname))});
            }
            for (const auto& alias : AndroidBoundaryCatalog(*boundary_api_).Aliases()) {
                files.push_back({alias.alias, std::make_shared<const std::vector<std::byte>>(
                                                  VirtualLibraryIdentityImage(alias.alias))});
            }
        }
        std::set<std::string> paths;
        for (const auto& file : files) {
            const auto path = "/system/lib/" + file.name;
            if (!paths.insert(GuestLibraryKey(path)).second) {
                throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                             "system library publication has duplicate identity: " + path);
            }
            try {
                static_cast<void>(filesystem.Stat(path));
            } catch (const VfsError& error) {
                if (error.ErrorNumber() == 2) continue;
                throw;
            }
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                         "system library publication path already exists: " + path);
        }
        for (const auto& file : files) {
            filesystem.PutReadOnlyFile(
                "/system/lib/" + file.name, file.image->size(),
                [image = file.image](const std::uint64_t offset, const std::span<std::byte> destination) {
                    if (offset >= image->size()) return std::size_t{};
                    const auto bytes = std::span{*image}.subspan(static_cast<std::size_t>(offset));
                    const auto count = std::min(bytes.size(), destination.size());
                    std::copy_n(bytes.begin(), count, destination.begin());
                    return count;
                });
        }
    }

    void IndexApkSonameAliases() {
        for (const auto& library : libraries_->Libraries()) {
            try {
                const auto image = loader::ParseElf32Arm(library.image);
                if (image.type != loader::Elf32ImageType::shared_object) {
                    continue;
                }
                const auto dynamic = loader::ReadElf32DynamicInfo(library.image, image);
                // The API 19 linker ignores DT_SONAME, so a virtual SO name never
                // selects an APK file through its DT_SONAME.
                if (!dynamic.soname.has_value() || *dynamic.soname == library.soname ||
                    libraries_->FindSoname(*dynamic.soname) != nullptr ||
                    (boundary_api_ == AndroidApi::api19 && IsBoundary(*dynamic.soname))) {
                    continue;
                }
                const auto [found, inserted] = apk_soname_aliases_.emplace(*dynamic.soname, &library);
                if (!inserted && found->second != &library) {
                    apk_soname_aliases_.erase(found);
                    ambiguous_apk_soname_aliases_.insert(*dynamic.soname);
                }
            } catch (const loader::ElfError&) {
                // Preserve load-time malformed-ELF failure semantics. An
                // unrelated bad APK entry must not make loader construction
                // fail merely because aliases are indexed eagerly.
            }
        }
    }

    [[nodiscard]] const loader::ApkNativeLibrary* FindApkLibraryIdentity(const std::string_view name) const {
        if (const auto* exact = libraries_->FindSoname(name); exact != nullptr) {
            return exact;
        }
        if (ambiguous_apk_soname_aliases_.contains(name)) {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::link_failure,
                                         "APK ELF DT_SONAME alias is ambiguous: " + std::string(name));
        }
        const auto alias = apk_soname_aliases_.find(name);
        return alias == apk_soname_aliases_.end() ? nullptr : alias->second;
    }

    [[nodiscard]] std::vector<ClosureModule> Closure(const ExplicitLibrary& root) const {
        std::vector<ClosureModule> result{
            {root.module_name, root.canonical_path, root.image, root.diagnostic_name, root.require_soname_match}};
        std::set<std::string, std::less<>> selected{root.module_name};
        for (std::size_t index = 0; index < result.size(); ++index) {
            const auto library = result[index];
            try {
                const auto image = loader::ParseElf32Arm(library.image);
                if (image.type != loader::Elf32ImageType::shared_object) {
                    throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::malformed_elf,
                                                 "native library is not ET_DYN: " + library.diagnostic_name);
                }
                const auto dynamic = loader::ReadElf32DynamicInfo(library.image, image);
                if (library.require_soname_match && dynamic.soname.has_value() && *dynamic.soname != library.name) {
                    throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::soname_mismatch,
                                                 "native dependency DT_SONAME disagrees with required identity: " +
                                                     library.diagnostic_name);
                }
                for (const auto& needed : dynamic.needed) {
                    if (selected.contains(needed) || (process_ && process_->HasLoadedModule(needed)) ||
                        IsBoundary(needed)) {
                        continue;
                    }
                    const auto* dependency = FindApkLibraryIdentity(needed);
                    if (dependency != nullptr) {
                        if (selected.insert(dependency->soname).second) {
                            result.push_back({dependency->soname,
                                              NativeLibraryLoader::SyntheticGuestPath(dependency->soname),
                                              dependency->image, dependency->entry_name, false});
                        }
                        continue;
                    }
                    auto system = FindSystemLibrary(needed);
                    if (!system && boundary_api_ == AndroidApi::api19) {
                        const auto slash = needed.rfind('/');
                        if (slash != std::string::npos) {
                            const auto basename = std::string_view(needed).substr(slash + 1U);
                            if (process_ && process_->HasLoadedModule(basename)) continue;
                            system = FindSystemLibrary(basename);
                        }
                    }
                    if (system && system->kind == LibraryKind::elf && selected.insert(system->module_name).second) {
                        result.push_back({system->module_name, system->canonical_path, system->image,
                                          system->diagnostic_name, system->require_soname_match});
                    }
                }
            } catch (const NativeLibraryLoadError&) {
                throw;
            } catch (const std::exception& error) {
                throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::malformed_elf,
                                             "native ELF is malformed: " + library.diagnostic_name + ": " +
                                                 error.what());
            }
        }
        return result;
    }

    NativeLibrarySources(AndroidGuestProcess& process, const loader::ApkSelectedNativeLibraries& libraries)
        : process_(&process),
          inventory_(std::vector<loader::ApkNativeLibrary>(libraries.Libraries().begin(), libraries.Libraries().end())),
          selected_(inventory_, libraries.Abi()), libraries_(&selected_) {
        IndexApkSonameAliases();
    }

    NativeLibrarySources(AndroidGuestProcess& process, const loader::ApkSelectedNativeLibraries& libraries,
                         const BionicProfile& bionic, const std::span<const BionicModuleSource> system_libraries)
        : NativeLibrarySources(&process, libraries, bionic, system_libraries) {}

    NativeLibrarySources(AndroidGuestProcess* process, const loader::ApkSelectedNativeLibraries& libraries,
                         const BionicProfile& bionic, const std::span<const BionicModuleSource> system_libraries)
        : process_(process),
          inventory_(std::vector<loader::ApkNativeLibrary>(libraries.Libraries().begin(), libraries.Libraries().end())),
          selected_(inventory_, libraries.Abi()), libraries_(&selected_), boundary_api_(bionic.api) {
        IndexApkSonameAliases();
        system_libraries_.reserve(system_libraries.size());
        for (const auto& source : system_libraries) {
            if (!IsLibraryBasename(source.name) || source.image.empty() ||
                std::any_of(system_libraries_.begin(), system_libraries_.end(), [&](const auto& existing) {
                    return GuestLibraryKey(existing.name) == GuestLibraryKey(source.name);
                })) {
                throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                             "dynamic Bionic system library source is invalid or duplicate: " +
                                                 source.name);
            }
            system_libraries_.push_back({source.name, std::make_shared<const std::vector<std::byte>>(
                                                          source.image.begin(), source.image.end())});
        }
    }

    ExplicitLibrary ResolveLibrary(const std::string_view logical_name) const {
        if (logical_name.empty() || logical_name.find('\0') != std::string_view::npos ||
            logical_name.find('/') != std::string_view::npos || logical_name.find('\\') != std::string_view::npos) {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                         "native logical library name is invalid");
        }
        const auto* library = libraries_->FindLogicalName(logical_name);
        if (library == nullptr) {
            const auto soname = "lib" + std::string(logical_name) + ".so";
            if (const auto system = FindSystemLibrary(soname)) return *system;
            for (const auto root : {"/data/app-lib/", "/vendor/lib/", "/system/lib/"}) {
                try {
                    return ResolvePath(std::string(root) + soname);
                } catch (const NativeLibraryLoadError& error) {
                    if (error.Reason() != NativeLibraryLoadErrorReason::library_not_found) throw;
                }
            }
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::library_not_found,
                                         "APK native logical library is unavailable: " + std::string(logical_name));
        }
        return {NativeLibraryLoader::SyntheticGuestPath(library->soname),
                library->soname,
                library->image,
                library->entry_name,
                false,
                {}};
    }

    ExplicitLibrary ResolvePath(const std::string_view guest_path) const {
        if (const auto* library = libraries_->FindEntryName(guest_path); library != nullptr) {
            return {NativeLibraryLoader::SyntheticGuestPath(library->soname),
                    library->soname,
                    library->image,
                    library->entry_name,
                    false,
                    {}};
        }

        const auto requested_path = CanonicalGuestLibraryPath(guest_path);
        auto canonical_path = GuestLibraryKey(requested_path);
        auto* filesystem = process_ ? process_->Filesystem() : nullptr;
        if (filesystem != nullptr) {
            try {
                canonical_path = filesystem->CanonicalPath(requested_path);
            } catch (const VfsError& error) {
                throw NativeLibraryLoadError(error.ErrorNumber() == 2 ? NativeLibraryLoadErrorReason::library_not_found
                                                                      : NativeLibraryLoadErrorReason::invalid_request,
                                             "guest native library is unavailable: " + requested_path + ": " +
                                                 error.what());
            }
        }
        if (canonical_path.starts_with(kSyntheticLibraryRoot)) {
            const auto soname = std::string_view(canonical_path).substr(kSyntheticLibraryRoot.size());
            const loader::ApkNativeLibrary* library = nullptr;
            if (IsLibraryBasename(soname)) {
                for (const auto& candidate : libraries_->Libraries()) {
                    if (candidate.abi != libraries_->Abi() ||
                        GuestLibraryKey(NativeLibraryLoader::SyntheticGuestPath(candidate.soname)) != canonical_path)
                        continue;
                    if (library != nullptr) {
                        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                                     "APK native guest path is ambiguous: " + canonical_path);
                    }
                    library = &candidate;
                }
            }
            if (library == nullptr) {
                throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::library_not_found,
                                             "APK native guest path is unavailable: " + std::string(guest_path));
            }
            return {NativeLibraryLoader::SyntheticGuestPath(library->soname),
                    library->soname,
                    library->image,
                    library->entry_name,
                    false,
                    {}};
        }
        if (canonical_path.starts_with("/system/lib/") && canonical_path.find('/', 12) == std::string::npos) {
            if (const auto system = FindSystemLibrary(canonical_path.substr(12))) return *system;
        }
        if (filesystem == nullptr) {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::library_not_found,
                                         "guest native library VFS is unavailable: " + requested_path);
        }
        auto image = std::make_shared<const std::vector<std::byte>>(ReadGuestLibraryImage(*filesystem, requested_path));
        try {
            canonical_path = filesystem->FileSpelling(requested_path);
        } catch (const VfsError& error) {
            // The file can be removed or replaced after its contents were read.
            throw NativeLibraryLoadError(error.ErrorNumber() == 2 ? NativeLibraryLoadErrorReason::library_not_found
                                                                  : NativeLibraryLoadErrorReason::invalid_request,
                                         "guest native library is unavailable: " + requested_path + ": " +
                                             error.what());
        }
        const auto separator = canonical_path.find_last_of('/');
        const auto module_name = canonical_path.substr(separator + 1U);
        return {canonical_path, module_name, *image, canonical_path, false, std::move(image)};
    }

    AndroidGuestApplicationLoad LoadResolved(const ExplicitLibrary& library, const std::uint64_t thread_id) const {
        if (library.kind == LibraryKind::virtual_so) {
            return process_->LoadApplicationModules(library.module_name, {}, thread_id);
        }
        if (IsBoundary(library.module_name)) {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::link_failure,
                                         "HLE boundary library must not be supplied as a guest ELF: " +
                                             library.module_name);
        }
        const auto closure = Closure(library);
        std::vector<AndroidGuestApplicationModuleSource> sources;
        sources.reserve(closure.size());
        for (const auto& module : closure) {
            sources.push_back({module.name, module.image, module.guest_path});
        }
        return process_->LoadApplicationModules(library.module_name, sources, thread_id);
    }

    AndroidGuestApplicationLoad LoadNative(const std::string_view path, const std::uint64_t thread_id) const {
        if (path.find('/') != std::string_view::npos) {
            if (!path.starts_with('/') && !libraries_->FindEntryName(path)) {
                auto* filesystem = process_->Filesystem();
                const auto working = filesystem ? filesystem->WorkingDirectory() : std::nullopt;
                if (!working)
                    throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                                 "relative dlopen path requires a guest working directory");
                return LoadResolved(ResolvePath(*working + "/" + std::string(path)), thread_id);
            }
            return LoadResolved(ResolvePath(path), thread_id);
        }
        if (!IsLibraryBasename(path)) {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                         "dlopen library name is invalid");
        }
        if (const auto* library = FindApkLibraryIdentity(path)) {
            return LoadResolved({NativeLibraryLoader::SyntheticGuestPath(library->soname),
                                 library->soname,
                                 library->image,
                                 library->entry_name,
                                 false,
                                 {}},
                                thread_id);
        }
        if (const auto system = FindSystemLibrary(path)) return LoadResolved(*system, thread_id);
        for (const auto root : {"/data/app-lib/", "/vendor/lib/", "/system/lib/"}) {
            try {
                return LoadResolved(ResolvePath(std::string(root) + std::string(path)), thread_id);
            } catch (const NativeLibraryLoadError& error) {
                if (error.Reason() != NativeLibraryLoadErrorReason::library_not_found) throw;
            }
        }
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::library_not_found,
                                     "native library is unavailable: " + std::string(path));
    }

private:
    AndroidGuestProcess* process_{};
    loader::ApkNativeLibraryInventory inventory_;
    loader::ApkSelectedNativeLibraries selected_;
    const loader::ApkSelectedNativeLibraries* libraries_{};
    std::optional<AndroidApi> boundary_api_;
    std::vector<OwnedSystemLibrary> system_libraries_;
    std::map<std::string, const loader::ApkNativeLibrary*, std::less<>> apk_soname_aliases_;
    std::set<std::string, std::less<>> ambiguous_apk_soname_aliases_;
};

std::vector<BionicOwnedModule>
CollectApkNativeLibraryClosure(const loader::ApkSelectedNativeLibraries& libraries, const BionicProfile& bionic,
                               const std::span<const BionicModuleSource> system_libraries,
                               const std::string_view root) {
    NativeLibrarySources sources(nullptr, libraries, bionic, system_libraries);
    const auto closure = sources.Closure(sources.ResolvePath(NativeLibraryLoader::SyntheticGuestPath(root)));
    std::vector<BionicOwnedModule> result;
    for (const auto& source : closure) {
        result.push_back({source.name, {source.image.begin(), source.image.end()}, memory::GuestAddress{}});
    }
    return result;
}

class NativeLibraryLoader::Impl final {
public:
    Impl(AndroidGuestProcess& process, const loader::ApkSelectedNativeLibraries& libraries)
        : process_(&process), sources_(std::make_shared<NativeLibrarySources>(process, libraries)) {
        InstallNativeSources();
    }

    Impl(AndroidGuestProcess& process, const loader::ApkSelectedNativeLibraries& libraries, const BionicProfile& bionic,
         const std::span<const BionicModuleSource> system_libraries, base::Logger* logger)
        : process_(&process),
          sources_(std::make_shared<NativeLibrarySources>(process, libraries, bionic, system_libraries)),
          logger_(logger) {
        InstallNativeSources();
    }

    void PublishSystemLibraries() const {
        auto* filesystem = process_->Filesystem();
        if (!filesystem) {
            throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                         "system library publication requires a guest VFS");
        }
        sources_->PublishSystemLibraries(*filesystem);
    }

    std::optional<std::string> FindLibraryPath(const std::string_view name) const {
        try {
            return sources_->ResolveLibrary(name).canonical_path;
        } catch (const NativeLibraryLoadError& error) {
            if (error.Reason() == NativeLibraryLoadErrorReason::invalid_request ||
                error.Reason() == NativeLibraryLoadErrorReason::library_not_found) {
                return std::nullopt;
            }
            throw;
        }
    }

    NativeLibraryLoadResult LoadLibrary(const std::string_view name, const JavaClassLoaderToken loader,
                                        const std::uint64_t thread_id) {
        return LoadResolved(sources_->ResolveLibrary(name), loader, thread_id, NativeLibraryEntry::java);
    }

    NativeLibraryLoadResult LoadPath(const std::string_view path, const JavaClassLoaderToken loader,
                                     const NativeLibraryEntry mode, const std::uint64_t thread_id) {
        return LoadResolved(sources_->ResolvePath(path), loader, thread_id, mode);
    }

    std::optional<NativeLibrarySnapshot> TrySnapshot() const {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return std::nullopt;
        NativeLibrarySnapshot result;
        result.total = records_.size();
        for (const auto& [path, entry] : records_) {
            static_cast<void>(path);
            if (result.records.size() == 128) break;
            const auto bounded = [](const std::string& text) {
                auto length = std::min<std::size_t>(text.size(), 512);
                while (length < text.size() && length && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80)
                    --length;
                return text.substr(0, length);
            };
            const auto& record = entry.record;
            result.records.push_back({record.handle, bounded(record.canonical_path), bounded(record.soname),
                                      record.class_loader, record.state, record.module_index, record.jni_version,
                                      record.jni_on_load_calls, bounded(record.failure)});
        }
        return result;
    }

    std::vector<NativeLibraryRecord> Records() const {
        std::scoped_lock lock(mutex_);
        std::vector<NativeLibraryRecord> result;
        result.reserve(records_.size());
        for (const auto& [path, entry] : records_) {
            static_cast<void>(path);
            result.push_back(entry.record);
        }
        return result;
    }

private:
    struct RegistryEntry final {
        NativeLibraryRecord record;
        bool jni_initialized{};
        std::thread::id loading_thread;
        NativeLibraryLoadErrorReason failure_reason{NativeLibraryLoadErrorReason::prior_failure};
    };

    using ExplicitLibrary = NativeLibrarySources::ExplicitLibrary;

    void InstallNativeSources() {
        process_->SetNativeLibraryLoadHandler(
            [sources = sources_](const std::string_view path, const std::uint64_t thread_id) {
                try {
                    return sources->LoadNative(path, thread_id);
                } catch (const NativeLibraryLoadError& error) {
                    throw loader::LinkError(error.what());
                }
            });
    }

    [[nodiscard]] NativeLibraryLoadResult LoadResolved(const ExplicitLibrary& library,
                                                       const JavaClassLoaderToken class_loader,
                                                       const std::uint64_t thread_id, const NativeLibraryEntry mode) {
        const auto canonical_path = library.canonical_path;
        const auto registry_key = GuestLibraryKey(canonical_path);
        NativeLibraryHandle handle{};
        {
            std::unique_lock lock(mutex_);
            const auto found = records_.find(registry_key);
            if (found != records_.end()) {
                auto& entry = found->second;
                if (entry.record.class_loader != class_loader) {
                    throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::cross_loader_conflict,
                                                 "native library is already associated with another "
                                                 "ClassLoader: " +
                                                     canonical_path);
                }
                if (entry.record.state == NativeLibraryLoadState::loading &&
                    entry.loading_thread == std::this_thread::get_id()) {
                    return ExistingResult(entry.record, true);
                }
                while (entry.record.state == NativeLibraryLoadState::loading) {
                    condition_.wait(lock);
                }
                if (entry.record.state == NativeLibraryLoadState::loaded) {
                    if (mode == NativeLibraryEntry::native_activity || entry.jni_initialized)
                        return ExistingResult(entry.record, false);
                    // dlopen-style NativeActivity load may later become an explicit
                    // Java load. Reuse the mapping; run JNI_OnLoad exactly once then.
                    handle = entry.record.handle;
                    entry.record.state = NativeLibraryLoadState::loading;
                    entry.loading_thread = std::this_thread::get_id();
                } else {
                    throw NativeLibraryLoadError(entry.failure_reason, entry.record.failure);
                }
            }
            if (handle == 0) {
                if (next_handle_ == 0) {
                    throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request,
                                                 "native library handle space is exhausted");
                }
                handle = next_handle_++;
                RegistryEntry entry;
                entry.record.handle = handle;
                entry.record.canonical_path = canonical_path;
                entry.record.soname = library.module_name;
                entry.record.class_loader = class_loader;
                entry.loading_thread = std::this_thread::get_id();
                records_.emplace(registry_key, std::move(entry));
            }
        }

        try {
            auto application = sources_->LoadResolved(library, thread_id);
            std::optional<std::uint32_t> jni_version;
            try {
                if (mode == NativeLibraryEntry::java)
                    jni_version = process_->InitializeExplicitJniLibrary(library.module_name, thread_id);
            } catch (const JniGuestOnLoadError& error) {
                const auto reason = error.reason == JniGuestOnLoadError::Reason::unsupported_version
                                        ? NativeLibraryLoadErrorReason::invalid_jni_version
                                        : NativeLibraryLoadErrorReason::jni_on_load_failure;
                throw NativeLibraryLoadError(reason, error.what(), error.pending);
            } catch (const std::exception& error) {
                throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::jni_on_load_failure, error.what());
            }

            std::scoped_lock lock(mutex_);
            auto& entry = records_.at(registry_key);
            entry.record.state = NativeLibraryLoadState::loaded;
            entry.record.module_index = application.root_module_index;
            entry.jni_initialized = mode == NativeLibraryEntry::java;
            entry.record.jni_version = jni_version;
            entry.record.jni_on_load_calls = jni_version.has_value() ? 1U : 0U;
            entry.loading_thread = {};
            condition_.notify_all();
            if (logger_ != nullptr) {
                std::vector<base::LogField> fields{
                    {"sequence", handle},
                    {"soname", library.module_name},
                    {"initialized_modules", static_cast<std::uint64_t>(application.initialized_modules.size())},
                    {"jni_on_load_calls", static_cast<std::uint64_t>(jni_version.has_value() ? 1U : 0U)}};
                if (application.mapped_range) {
                    fields.push_back({"load_bias", base::GuestAddress{application.load_bias.Value()}});
                    fields.push_back({"mapped_start", base::GuestAddress{application.mapped_range->Start().Value()}});
                    fields.push_back(
                        {"mapped_end_exclusive", base::GuestAddress{application.mapped_range->EndExclusive()}});
                }
                logger_->Write(base::LogLevel::info, "runtime.native_library", "explicit native load completed", {},
                               std::move(fields), {.mode = base::RateLimitMode::none});
            }
            return {handle,
                    canonical_path,
                    application.root_module_index,
                    std::move(application.initialized_modules),
                    jni_version,
                    false,
                    false};
        } catch (const NativeLibraryLoadError& error) {
            Fail(registry_key, error.Reason(), error.what());
            throw;
        } catch (const AndroidGuestProcessError& error) {
            const auto reason = ClassifyProcessFailure(error.what());
            Fail(registry_key, reason, error.what());
            throw NativeLibraryLoadError(reason, error.what());
        } catch (const std::exception& error) {
            const auto reason = ClassifyProcessFailure(error.what());
            Fail(registry_key, reason, error.what());
            throw NativeLibraryLoadError(reason, error.what());
        }
    }

    [[nodiscard]] static NativeLibraryLoadResult ExistingResult(const NativeLibraryRecord& record,
                                                                const bool recursive) {
        return {record.handle, record.canonical_path, record.module_index, {}, record.jni_version, true, recursive};
    }

    void Fail(const std::string& registry_key, const NativeLibraryLoadErrorReason reason,
              const std::string_view message) {
        std::scoped_lock lock(mutex_);
        auto& entry = records_.at(registry_key);
        entry.record.state = NativeLibraryLoadState::failed;
        entry.record.failure = std::string(message);
        entry.failure_reason = reason;
        entry.loading_thread = {};
        condition_.notify_all();
    }

    AndroidGuestProcess* process_{};
    std::shared_ptr<NativeLibrarySources> sources_;
    base::Logger* logger_{};
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::map<std::string, RegistryEntry, std::less<>> records_;
    NativeLibraryHandle next_handle_{1};
};

NativeLibraryLoader::NativeLibraryLoader(AndroidGuestProcess& process,
                                         const loader::ApkSelectedNativeLibraries& libraries)
    : impl_(std::make_unique<Impl>(process, libraries)) {}

NativeLibraryLoader::NativeLibraryLoader(AndroidGuestProcess& process,
                                         const loader::ApkSelectedNativeLibraries& libraries,
                                         const BionicProfile& bionic,
                                         const std::span<const BionicModuleSource> system_libraries,
                                         base::Logger* logger)
    : impl_(std::make_unique<Impl>(process, libraries, bionic, system_libraries, logger)) {}

NativeLibraryLoader::~NativeLibraryLoader() = default;

void NativeLibraryLoader::PublishSystemLibraries() {
    impl_->PublishSystemLibraries();
}

std::optional<std::string> NativeLibraryLoader::FindLibraryPath(const std::string_view logical_name) const {
    return impl_->FindLibraryPath(logical_name);
}

NativeLibraryLoadResult NativeLibraryLoader::LoadLibrary(const std::string_view logical_name,
                                                         const JavaClassLoaderToken class_loader,
                                                         const std::uint64_t thread_id) {
    return impl_->LoadLibrary(logical_name, class_loader, thread_id);
}

NativeLibraryLoadResult NativeLibraryLoader::LoadPath(const std::string_view guest_path,
                                                      const JavaClassLoaderToken class_loader,
                                                      const NativeLibraryEntry entry, const std::uint64_t thread_id) {
    return impl_->LoadPath(guest_path, class_loader, entry, thread_id);
}

std::vector<NativeLibraryRecord> NativeLibraryLoader::Records() const {
    return impl_->Records();
}

std::string NativeLibraryLoader::SyntheticGuestPath(const std::string_view soname) {
    if (!IsLibraryBasename(soname)) {
        throw NativeLibraryLoadError(NativeLibraryLoadErrorReason::invalid_request, "native library soname is invalid");
    }
    return std::string(kSyntheticLibraryRoot) + std::string(soname);
}

}  // namespace ogplay::runtime

namespace ogplay::runtime {
std::optional<NativeLibrarySnapshot> NativeLibraryLoader::TrySnapshot() const {
    return impl_->TrySnapshot();
}
}  // namespace ogplay::runtime
