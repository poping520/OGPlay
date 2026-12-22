#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/loader/apk_native.h"
#include "ogplay/runtime/bionic/bionic_module_set.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"

namespace ogplay::runtime {

using JavaClassLoaderToken = std::uint64_t;
using NativeLibraryHandle = std::uint64_t;

enum class NativeLibraryEntry : std::uint8_t { java, native_activity };

enum class NativeLibraryLoadState : std::uint8_t {
    loading,
    loaded,
    failed,
};

enum class NativeLibraryLoadErrorReason : std::uint8_t {
    invalid_request,
    library_not_found,
    malformed_elf,
    soname_mismatch,
    unresolved_dependency,
    link_failure,
    constructor_failure,
    jni_on_load_failure,
    invalid_jni_version,
    cross_loader_conflict,
    prior_failure,
};

class NativeLibraryLoadError final : public std::runtime_error {
public:
    NativeLibraryLoadError(NativeLibraryLoadErrorReason reason, std::string message,
                           std::optional<JniObjectIdentity> pending = std::nullopt);
    [[nodiscard]] NativeLibraryLoadErrorReason Reason() const noexcept;

    // Only the initiating Java call can consume this thread-local exception.
    [[nodiscard]] std::optional<JniObjectIdentity> PendingThrowable() const noexcept { return pending_; }

private:
    NativeLibraryLoadErrorReason reason_;
    std::optional<JniObjectIdentity> pending_;
};

struct NativeLibraryLoadResult final {
    NativeLibraryHandle handle{};
    std::string canonical_path;
    std::size_t module_index{};
    std::vector<std::string> initialized_modules;
    std::optional<std::uint32_t> jni_version;
    bool already_loaded{};
    bool recursive{};
};

struct NativeLibraryRecord final {
    NativeLibraryHandle handle{};
    std::string canonical_path;
    std::string soname;
    JavaClassLoaderToken class_loader{};
    NativeLibraryLoadState state{NativeLibraryLoadState::loading};
    std::size_t module_index{};
    std::optional<std::uint32_t> jni_version;
    std::uint64_t jni_on_load_calls{};
    std::string failure;
};

struct NativeLibrarySnapshot final {
    std::vector<NativeLibraryRecord> records;
    std::size_t total{};
};

// Static inspection uses the exact APK/SONAME/system dependency selection of
// native loading, without a process, mappings, constructors or JNI execution.
[[nodiscard]] std::vector<BionicOwnedModule> CollectApkNativeLibraryClosure(
    const loader::ApkSelectedNativeLibraries& libraries,
    const BionicProfile& bionic, std::span<const BionicModuleSource> system_libraries,
    std::string_view root);

class NativeLibraryLoader final {
public:
    NativeLibraryLoader(
        AndroidGuestProcess& process,
        const loader::ApkSelectedNativeLibraries& libraries);
    NativeLibraryLoader(AndroidGuestProcess& process, const loader::ApkSelectedNativeLibraries& libraries,
                        const BionicProfile& bionic, std::span<const BionicModuleSource> system_libraries,
                        base::Logger* logger = nullptr);
    ~NativeLibraryLoader();
    NativeLibraryLoader(const NativeLibraryLoader&) = delete;
    NativeLibraryLoader& operator=(const NativeLibraryLoader&) = delete;

    // Publish system ELF and virtual SO identity files before constructing the
    // Java bridge. Existing VFS paths are conflicts; nodes retain their bytes.
    void PublishSystemLibraries();

    // Resolve a logical name without mapping, constructors or JNI execution.
    // Invalid or unavailable names have no path.
    [[nodiscard]] std::optional<std::string> FindLibraryPath(
        std::string_view logical_name) const;
    [[nodiscard]] NativeLibraryLoadResult LoadLibrary(std::string_view logical_name, JavaClassLoaderToken class_loader,
                                                      std::uint64_t thread_id = AndroidGuestProcess::kRootThreadId);
    [[nodiscard]] NativeLibraryLoadResult LoadPath(std::string_view guest_path, JavaClassLoaderToken class_loader,
                                                   NativeLibraryEntry entry = NativeLibraryEntry::java,
                                                   std::uint64_t thread_id = AndroidGuestProcess::kRootThreadId);
    [[nodiscard]] std::optional<NativeLibrarySnapshot> TrySnapshot() const;
    [[nodiscard]] std::vector<NativeLibraryRecord> Records() const;

    [[nodiscard]] static std::string SyntheticGuestPath(
        std::string_view soname);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ogplay::runtime
