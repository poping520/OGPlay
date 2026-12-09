#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/loader/elf.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "ogplay/runtime/integration/native_library_loader.h"
#include "ogplay/runtime/vfs/vfs.h"
#include "ogplay/session/android_app_process.h"

namespace ogplay::test::container_traversal {
struct AndroidTestRuntime;
}

namespace ogplay::test::native_library {

struct AppElfOptions final {
    std::string soname;
    std::string dependency;
    std::optional<std::uint32_t> jni_version;
    bool constructor{true};
    bool call_aps5_callback{};
    ogplay::memory::GuestAddress jni_initializer_thread_ids{};
};

void Put16(std::vector<std::byte>& bytes, const std::size_t offset, const std::uint16_t value);

void Put32(std::vector<std::byte>& bytes, const std::size_t offset, const std::uint32_t value);

[[nodiscard]] std::vector<std::byte> LibcElf();
[[nodiscard]] std::vector<std::byte> NativeActivityElf(bool overwrite_callbacks = false);

[[nodiscard]] std::uint32_t EnvironmentThunk(const std::string_view name);

[[nodiscard]] std::vector<std::byte> AppElf(const AppElfOptions& options);

[[nodiscard]] ogplay::loader::ApkNativeLibrary Library(std::string soname, std::vector<std::byte> image);

[[nodiscard]] std::vector<std::uint8_t> ReadDexFixture(const std::string& name);

[[nodiscard]] std::vector<std::byte> ReadPayloadBytes(const std::string& relative);
void MountTestSystemPayload(ogplay::runtime::VirtualFileSystem& filesystem);

[[nodiscard]] ogplay::loader::AndroidManifestFacts AppManifest(const std::string& activity,
                                                               const bool has_launcher = true);

struct FixtureProcess final {
    std::vector<std::byte> libc{LibcElf()};
    ogplay::loader::Elf32ModuleInput libc_input{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    std::unique_ptr<ogplay::runtime::AndroidGuestProcess> process{ogplay::runtime::AndroidGuestProcess::Start(
        {19, std::span{&libc_input, 1}, {}, 64, 36, UINT64_C(100000), 1, &filesystem, {}})};
};

struct ApplicationProcess final {
    std::vector<std::byte> libc{LibcElf()};
    std::vector<std::byte> native_a{AppElf({"liba.so", "libc.so", ogplay::runtime::kJniVersion1_6})};
    ogplay::runtime::VirtualFileSystem filesystem;
    std::unique_ptr<ogplay::runtime::AndroidGuestCallSession> session;
    std::unique_ptr<ogplay::loader::ApkNativeLibraryInventory> inventory;
    std::unique_ptr<ogplay::loader::ApkSelectedNativeLibraries> selected;
    std::unique_ptr<ogplay::runtime::NativeLibraryLoader> libraries;
    std::shared_ptr<ogplay::runtime::DexVmAndroidContext> context;
    ogplay::base::CapabilityLedger ledger;
    std::unique_ptr<ogplay::runtime::DexVmGuestBridge> bridge;
    std::size_t globals_before_bridge{};
    ogplay::base::Logger logger;

    explicit ApplicationProcess(ogplay::runtime::dexvm::InterpreterBackend backend =
                                    ogplay::runtime::dexvm::InterpreterBackend::threaded,
                                const std::optional<std::string_view> working_directory = std::nullopt,
                                const std::string& dex_fixture = "application.dex",
                                const ogplay::runtime::dexvm::JavaObjectModelConfig heap = {});

    ~ApplicationProcess();

    [[nodiscard]] std::int32_t CallStaticInt(const std::string& owner, const std::string& name);
};

// Native-backed value fixture for ROM Context/Manager JNI tests.
struct RomValueProcess final {
    ogplay::base::CapabilityLedger ledger;
    ogplay::base::Logger logger;
    std::shared_ptr<ogplay::runtime::DexVmAndroidContext> context{
        std::make_shared<ogplay::runtime::DexVmAndroidContext>()};
    ogplay::runtime::VirtualFileSystem filesystem;
    std::unique_ptr<ogplay::test::container_traversal::AndroidTestRuntime> runtime;
    ogplay::runtime::DexVmGuestBridge* bridge{};
    ogplay::runtime::AndroidGuestCallSession* session{};
    explicit RomValueProcess(ogplay::runtime::dexvm::InterpreterBackend backend);
    ~RomValueProcess();
};

class MainThreadActions final {
public:
    void Install(ogplay::session::AndroidAppProcessRequest& request);
    void Run(ogplay::session::AndroidAppProcess& app, const std::function<void()>& action);

private:
    struct MainAction {
        std::function<void()> run;
        std::promise<void> done;
    };

    std::map<std::uint32_t, std::shared_ptr<MainAction>> pending_;
};

struct OrchestratedApp final {
    struct Viewport {
        std::uint32_t width, height;
    };

    std::vector<std::byte> libc{LibcElf()};
    std::vector<std::byte> native_a{AppElf({"liba.so", "libc.so", ogplay::runtime::kJniVersion1_6})};
    ogplay::runtime::VirtualFileSystem filesystem;
    std::shared_ptr<ogplay::runtime::DexVmAndroidContext> context{
        std::make_shared<ogplay::runtime::DexVmAndroidContext>()};
    ogplay::base::CapabilityLedger ledger;
    ogplay::base::Logger logger;
    MainThreadActions main_actions;
    std::unique_ptr<ogplay::session::AndroidAppProcess> app;

    explicit OrchestratedApp(const std::string& activity, const bool has_launcher = true, const bool with_native = true,
                             const std::string& launcher_alias = {},
                             const std::vector<ogplay::loader::AndroidManifestServiceComponent>& services = {},
                             const bool application_enabled = true,
                             const ogplay::runtime::dexvm::InterpreterBackend interpreter_backend =
                                 ogplay::runtime::dexvm::InterpreterBackend::threaded,
                             const std::string& application_class = "android.app.Application",
                             std::function<void()> pump_host_events = {}, Viewport viewport = {64, 36},
                             std::vector<std::string> gl_textures = {}, bool large_heap = false,
                             ogplay::runtime::dexvm::DexVmDiagnosticsConfig diagnostics = {},
                             std::uint64_t maximum_ticks_per_call = UINT64_C(100000000),
                             bool overwrite_native_activity_callbacks = false);

    void RunOnMainThread(const std::function<void()>& action);
    ogplay::runtime::dexvm::VmCallOutcome CallGuest(ogplay::runtime::dexvm::VmMethodId method,
                                                    std::span<const ogplay::runtime::dexvm::VmValue> arguments);
    ogplay::runtime::dexvm::VmValue CallGuest(ogplay::runtime::dexvm::VmObjectRef receiver, const char* name,
                                              const char* descriptor,
                                              std::vector<ogplay::runtime::dexvm::VmValue> arguments = {});
    ogplay::runtime::dexvm::VmObjectRef NewGuest(std::string_view descriptor);
    [[nodiscard]] std::int32_t ReadStaticInt(const std::string& owner, const std::string& name);
    [[nodiscard]] std::int32_t CallStaticInt(const std::string& owner, const std::string& name);
};

}  // namespace ogplay::test::native_library
