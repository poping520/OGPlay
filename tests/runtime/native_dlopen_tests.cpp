#include "runtime/boundary/core/boundary_symbols.h"
#include "ogplay/runtime/dexvm/big_int_runtime.h"
#include <set>
#include "ogplay/runtime/integration/native_activity_runtime.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "runtime/integration/dexvm_android/shared.h"
#include "../fixtures/bitmap_decode_data.h"
#include <chrono>
#include <atomic>
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "../dexvm/boot_dex.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <future>
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include <thread>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include "ogplay/runtime/dexvm/reflection.h"

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/logger.h"
#include "ogplay/loader/elf.h"
#include "ogplay/runtime/dexvm/access_flags.h"
#include "ogplay/runtime/dexvm/class_loader_facade.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "ogplay/runtime/integration/native_library_loader.h"
#include "ogplay/runtime/integration/apk_assets.h"
#include "ogplay/runtime/jni/jni.h"
#include "ogplay/runtime/jni/jni_java_vm.h"
#include "ogplay/runtime/jni/jni_field_store.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "ogplay/runtime/jni/jni_object_array.h"
#include "ogplay/runtime/jni_guest/jni_guest_abi.h"
#include "ogplay/runtime/jni_guest/jni_guest_static_calls.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/cpu/interpreter.h"
#include "ogplay/memory/bus.h"
#include "ogplay/session/android_app_process.h"
#include "ogplay/session/dex_activity_lifecycle.h"
#include "ogplay/video/fake_video_player.h"

#include "native_library_fixture.h"

using namespace ogplay::test::native_library;

namespace {

// Real ARM constructors record their order in guest memory and optionally
// reopen a library through the production libdl thunk.
std::vector<std::byte> NativeDlopenElf(const AppElfOptions& options, const ogplay::memory::GuestAddress sequence,
                                       const std::string_view reopen = {}) {
    auto bytes = AppElf(options);
    const std::array code{
        0xe92d4010U, 0xe59f4030U, 0xe08f4004U, 0xe59f302cU, 0xe5932000U, 0xe2822001U, 0xe5832000U,
        0xe5842000U, 0xe28f0068U, 0xe3a01001U, 0xe59f3014U, 0xe12fff33U, 0xe5840004U, 0xe8bd8010U,
    };
    for (std::size_t i = 0; i < code.size(); ++i)
        Put32(bytes, 0x1010U + i * 4U, code[i]);
    if (reopen.empty()) Put32(bytes, 0x1030U, 0xe8bd8010U);
    Put32(bytes, 0x104cU, 0x10250U - 0x20020U);
    Put32(bytes, 0x1050U, sequence.Value());
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols();
    const ogplay::runtime::BionicHleSymbolProvider provider(symbols);
    Put32(bytes, 0x1054U, provider.Lookup("libdl.so", "dlopen")->Value());
    REQUIRE(reopen.size() < 0x60U);
    for (std::size_t i = 0; i < reopen.size(); ++i)
        bytes[0x10a0U + i] = static_cast<std::byte>(reopen[i]);
    if (options.jni_version) {
        Put32(bytes, 0x1000U, 0xea000016U);  // OnLoad branches to its counter body.
        const std::array on_load{0xe59f3014U, 0xe08f3003U, 0xe5932000U, 0xe2822001U,
                                 0xe5832000U, 0xe59f0004U, 0xe12fff1eU};
        for (std::size_t i = 0; i < on_load.size(); ++i)
            Put32(bytes, 0x1060U + i * 4U, on_load[i]);
        Put32(bytes, 0x107cU, 0x10258U - 0x2006cU);
        Put32(bytes, 0x1080U, *options.jni_version);
    }
    return bytes;
}

std::uint32_t NativeDlCall(ogplay::runtime::AndroidGuestProcess& process, const char* operation,
                           const std::array<std::uint32_t, 4> arguments, const std::uint64_t thread = 1U) {
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols();
    const ogplay::runtime::BionicHleSymbolProvider provider(symbols);
    ogplay::runtime::A32GuestCallFrame frame{*provider.Lookup("libdl.so", operation), arguments, {}};
    frame.thread_id = thread;
    return process.Invoke(frame).return_value;
}

std::uint32_t NativeOpen(ogplay::runtime::AndroidGuestProcess& process, const std::string_view path,
                         const std::uint64_t thread = 1U) {
    const auto access = process.GuestMemoryAccess();
    const auto scratch = access.allocate(static_cast<std::uint32_t>(path.size() + 1U));
    std::vector<std::byte> bytes(path.size() + 1U);
    for (std::size_t i = 0; i < path.size(); ++i)
        bytes[i] = static_cast<std::byte>(path[i]);
    access.write(scratch, bytes);
    try {
        const auto handle = NativeDlCall(process, "dlopen", {scratch.Value(), 1U, 0U, 0U}, thread);
        access.release(scratch, static_cast<std::uint32_t>(bytes.size()));
        return handle;
    } catch (...) {
        access.release(scratch, static_cast<std::uint32_t>(bytes.size()));
        throw;
    }
}

std::uint32_t ReadNativeWord(ogplay::runtime::AndroidGuestProcess& process,
                             const ogplay::memory::GuestAddress address) {
    std::array<std::byte, 4> bytes{};
    process.GuestMemoryAccess().read(address, bytes);
    std::uint32_t result{};
    for (std::size_t i = 0; i < 4; ++i)
        result |= std::to_integer<std::uint32_t>(bytes[i]) << (i * 8U);
    return result;
}

ogplay::memory::GuestAddress NativeState(ogplay::runtime::AndroidGuestProcess& process,
                                         const std::string_view library) {
    const auto load = process.LoadApplicationModules(library, {});
    return process.FindModuleExport(load.root_module_index, "JNI_OnLoad").Subtract(0x20000U).Add(0x10250U);
}

}  // namespace

TEST_CASE("APS-10 native dlopen shares mappings constructors and Java initialization") {
    using namespace ogplay;
    FixtureProcess fixture;
    const auto sequence = fixture.process->GuestMemoryAccess().allocate(4U);
    loader::ApkNativeLibraryInventory inventory{{
        Library("liba.so", NativeDlopenElf({"liba.so", "libb.so", runtime::kJniVersion1_6}, sequence)),
        Library("libb.so",
                NativeDlopenElf({"libb.so", "", runtime::kJniVersion1_4}, sequence, "/data/app-lib/liba.so")),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected);
    const auto handle = NativeOpen(*fixture.process, "/data/app-lib/liba.so");
    REQUIRE(handle != 0U);
    CHECK(fixture.process->ApplicationModuleCount() == 2U);
    CHECK(java.Records().empty());
    CHECK(ReadNativeWord(*fixture.process, NativeState(*fixture.process, "liba.so").Add(8U)) == 0U);
    CHECK(ReadNativeWord(*fixture.process, NativeState(*fixture.process, "libb.so").Add(8U)) == 0U);
    CHECK(ReadNativeWord(*fixture.process, sequence) == 2U);
    CHECK(ReadNativeWord(*fixture.process, NativeState(*fixture.process, "libb.so")) == 1U);
    CHECK(ReadNativeWord(*fixture.process, NativeState(*fixture.process, "liba.so")) == 2U);
    CHECK(ReadNativeWord(*fixture.process, NativeState(*fixture.process, "libb.so").Add(4U)) == handle);
    CHECK(NativeOpen(*fixture.process, "liba.so") == handle);
    CHECK(ReadNativeWord(*fixture.process, sequence) == 2U);
    // The self-open in B and the explicit reopen each hold a reference.
    CHECK(NativeDlCall(*fixture.process, "dlclose", {handle, 0, 0, 0}) == 0U);
    CHECK(NativeDlCall(*fixture.process, "dlclose", {handle, 0, 0, 0}) == 0U);
    const auto java_load = java.LoadLibrary("a", 7U);
    CHECK(java_load.initialized_modules.empty());
    CHECK(java_load.jni_version == runtime::kJniVersion1_6);
    CHECK(ReadNativeWord(*fixture.process, NativeState(*fixture.process, "liba.so").Add(8U)) == 1U);
    CHECK(java.Records().at(0).jni_on_load_calls == 1U);
    CHECK(java.LoadLibrary("a", 7U).already_loaded);
    CHECK(java.Records().at(0).jni_on_load_calls == 1U);
    CHECK_THROWS_AS(static_cast<void>(java.LoadLibrary("a", 8U)), runtime::NativeLibraryLoadError);
    CHECK(NativeOpen(*fixture.process, "/data/app-lib/libb.so") != 0U);
    CHECK(java.Records().size() == 1U);
    fixture.process->GuestMemoryAccess().release(sequence, 4U);
}

TEST_CASE("APS-10 native dlopen preserves paths sources and recoverable link errors") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{{
        Library("libbad.so", std::vector<std::byte>(4U)),
        Library("libmissing.so", AppElf({"libmissing.so", "libabsent.so", std::nullopt})),
        Library("liba.so", AppElf({"liba.so", "", runtime::kJniVersion1_6})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    const auto system = AppElf({"libsys.so", "", std::nullopt});
    const runtime::BionicModuleSource systems[]{{"libsys.so", system}};
    {
        runtime::NativeLibraryLoader java(*fixture.process, selected, runtime::SelectBionicProfile(19), systems);
        CHECK(NativeOpen(*fixture.process, "/wrong/liba.so") == 0U);
        CHECK_FALSE(fixture.process->HasLoadedModule("liba.so"));
    }
    // Native sources outlive the Java registry object and own their bytes.
    CHECK(NativeOpen(*fixture.process, "liba.so") != 0U);
    CHECK(NativeOpen(*fixture.process, "/system/lib/libsys.so") != 0U);
    for (const auto name : {"libbad.so", "libmissing.so", "libabsent.so"}) {
        CAPTURE(name);
        CHECK(NativeOpen(*fixture.process, name) == 0U);
        const auto error = NativeDlCall(*fixture.process, "dlerror", {});
        REQUIRE(error != 0U);
        CHECK(ReadNativeWord(*fixture.process, memory::GuestAddress{error}) != 0U);
        CHECK(NativeDlCall(*fixture.process, "dlerror", {}) == 0U);
    }
    const auto vfs = AppElf({"libvfs.so", "", std::nullopt});
    fixture.filesystem.PutFile("/data/files/libvfs.so", vfs, false);
    CHECK(NativeOpen(*fixture.process, "/data/files/libvfs.so") != 0U);
    CHECK_FALSE(fixture.process->HasLoadedModule("libmissing.so"));
    CHECK_FALSE(fixture.process->HasLoadedModule("libbad.so"));
}

TEST_CASE("native RTLD_DEFAULT finds application exports loaded through dlopen or Java") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{{
        Library("libglobal.so", AppElf({"libglobal.so", "", runtime::kJniVersion1_6})),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected);
    const auto access = fixture.process->GuestMemoryAccess();
    constexpr char symbol[] = "JNI_OnLoad";
    const auto name = access.allocate(sizeof(symbol));
    access.write(name, std::as_bytes(std::span{symbol}));
    const auto global_symbol = [&] {
        return NativeDlCall(*fixture.process, "dlsym", {0xffffffffU, name.Value(), 0U, 0U});
    };

    std::uint32_t java_symbol{};
    SUBCASE("dlopen first") {
        CHECK(java.Records().empty());
    }
    SUBCASE("Java NativeLibraryLoader first") {
        const auto loaded = java.LoadLibrary("global", 7U);
        java_symbol = fixture.process->FindModuleExport(loaded.module_index, symbol).Value();
        CHECK(global_symbol() == java_symbol);
    }
    const auto handle = NativeOpen(*fixture.process, "libglobal.so");
    REQUIRE(handle != 0U);
    const auto address = global_symbol();
    CHECK(address != 0U);
    CHECK(address == NativeDlCall(*fixture.process, "dlsym", {handle, name.Value(), 0U, 0U}));
    if (java_symbol != 0U) CHECK(address == java_symbol);
    CHECK(NativeDlCall(*fixture.process, "dlerror", {}) == 0U);
    access.release(name, sizeof(symbol));

    constexpr char missing_symbol[] = "missing_global_export";
    const auto missing = access.allocate(sizeof(missing_symbol));
    access.write(missing, std::as_bytes(std::span{missing_symbol}));
    CHECK(NativeDlCall(*fixture.process, "dlsym", {0xffffffffU, missing.Value(), 0U, 0U}) == 0U);
    const auto error = NativeDlCall(*fixture.process, "dlerror", {});
    REQUIRE(error != 0U);
    CHECK(ReadNativeWord(*fixture.process, memory::GuestAddress{error}) != 0U);
    CHECK(NativeDlCall(*fixture.process, "dlerror", {}) == 0U);
    access.release(missing, sizeof(missing_symbol));
}

TEST_CASE("APS-10 native constructor guest exit propagates past dlerror") {
    using namespace ogplay;
    FixtureProcess fixture;
    auto image = AppElf({"libexit.so", "", std::nullopt});
    Put32(image, 0x1010U, 0xe3a07001U);  // SYS_exit
    Put32(image, 0x1014U, 0xe3a00011U);
    Put32(image, 0x1018U, 0xef000000U);
    loader::ApkNativeLibraryInventory inventory{{Library("libexit.so", std::move(image))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected);
    CHECK_THROWS_AS(static_cast<void>(NativeOpen(*fixture.process, "libexit.so")), runtime::A32GuestCallExit);
    CHECK(java.Records().empty());
}

TEST_CASE("APS-10 linker waits for another thread constructor completion") {
    using namespace ogplay;
    auto libc = LibcElf();
    const loader::Elf32ModuleInput input{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    std::promise<void> constructor_entered, release_constructor, second_started;
    auto entered = constructor_entered.get_future();
    auto release = release_constructor.get_future().share();
    auto started = second_started.get_future();
    std::atomic<bool> block{false};
    runtime::AndroidGuestProcessRequest request;
    request.system_modules = std::span{&input, 1U};
    request.width = 64U;
    request.height = 36U;
    request.maximum_ticks_per_call = 100000U;
    request.filesystem = &filesystem;
    request.guest_call_slice_observer = [&](const std::uint64_t) {
        if (block.exchange(false)) {
            constructor_entered.set_value();
            release.wait();
        }
    };
    auto process = runtime::AndroidGuestProcess::Start(request);
    process->PrepareDexVmThread(2U, 0U);
    auto image = AppElf({"liba.so", "", runtime::kJniVersion1_6});
    Put32(image, 0x1010U, 0xe92d4080U);  // push {r7, lr}
    Put32(image, 0x1014U, 0xe3a070e0U);  // SYS_gettid
    Put32(image, 0x1018U, 0xef000000U);
    Put32(image, 0x101cU, 0xe8bd8080U);  // pop {r7, pc}
    loader::ApkNativeLibraryInventory inventory{{Library("liba.so", std::move(image))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*process, selected);
    block = true;
    auto first = std::async(std::launch::async, [&] { return java.LoadLibrary("a", 7U); });
    const auto ready = entered.wait_for(std::chrono::seconds(5));
    if (ready != std::future_status::ready) release_constructor.set_value();
    REQUIRE(ready == std::future_status::ready);
    auto second = std::async(std::launch::async, [&] {
        second_started.set_value();
        return NativeOpen(*process, "liba.so", 2U);
    });
    started.wait();
    CHECK(second.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    release_constructor.set_value();
    REQUIRE(first.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(second.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(first.get().jni_version == runtime::kJniVersion1_6);
    CHECK(second.get() != 0U);
    CHECK(process->ApplicationModuleCount() == 1U);
    process->ReleaseDexVmThread(2U);
}

TEST_CASE("APS-10 native sources stay in selected ABI and retain constructor faults") {
    using namespace ogplay;
    FixtureProcess fixture;
    auto foreign = Library("libforeign.so", std::vector<std::byte>(4U));
    foreign.abi = loader::AndroidArmAbi::armeabi;
    foreign.entry_name = "lib/armeabi/libforeign.so";
    auto bad_ctor = AppElf({"libfault.so", "", std::nullopt});
    Put32(bad_ctor, 0x1010U, 0xe7f000f0U);  // Undefined instruction.
    loader::ApkNativeLibraryInventory inventory{{std::move(foreign), Library("libfault.so", std::move(bad_ctor))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected);
    CHECK(NativeOpen(*fixture.process, "libforeign.so") == 0U);
    CHECK_FALSE(fixture.process->HasLoadedModule("libforeign.so"));
    CHECK_THROWS(static_cast<void>(NativeOpen(*fixture.process, "libfault.so")));
    // Mapping survives guest side effects; the original ctor fault is rethrown,
    // never reported as a successfully initialized module on a later request.
    CHECK_THROWS(static_cast<void>(fixture.process->LoadApplicationModules("libfault.so", {})));
    CHECK(java.Records().empty());
}

TEST_CASE("native dlopen and Java virtual SO loads share a module in either order") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{std::vector<loader::ApkNativeLibrary>{}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    runtime::NativeLibraryLoadResult loaded;
    std::uint32_t handle{};
    SUBCASE("Java first") {
        loaded = java.LoadPath("/system/lib/libOpenSLES.so", 7U);
        handle = NativeOpen(*fixture.process, "libOpenSLES.so");
    }
    SUBCASE("dlopen first") {
        handle = NativeOpen(*fixture.process, "libOpenSLES.so");
        CHECK(fixture.process->HasLoadedModule("libOpenSLES.so"));
        CHECK(java.Records().empty());
        loaded = java.LoadPath("/system/lib/libOpenSLES.so", 7U);
    }
    SUBCASE("mixed case dlopen first") {
        handle = NativeOpen(*fixture.process, "/SYSTEM/LIB/LIBOPENSLES.SO");
        loaded = java.LoadLibrary("OpenSLES", 7U);
    }
    REQUIRE(handle != 0U);
    CHECK(NativeOpen(*fixture.process, "libOpenSLES.so") == handle);
    CHECK(loaded.canonical_path == "/system/lib/libOpenSLES.so");
    CHECK(fixture.process->LoadApplicationModules("libOpenSLES.so", {}).root_module_index == loaded.module_index);
    CHECK(fixture.process->ApplicationModuleCount() == 0U);
    CHECK(java.LoadPath("/SYSTEM/LIB/LIBOPENSLES.SO", 7U).handle == loaded.handle);
    REQUIRE(java.Records().size() == 1U);
    CHECK(java.Records()[0].jni_on_load_calls == 0U);
    const auto access = fixture.process->GuestMemoryAccess();
    constexpr char symbol[] = "slCreateEngine";
    const auto name = access.allocate(sizeof(symbol));
    access.write(name, std::as_bytes(std::span{symbol}));
    const auto symbols = runtime::detail::BuildAndroidBoundarySymbols();
    const runtime::BionicHleSymbolProvider provider(symbols);
    CHECK(NativeDlCall(*fixture.process, "dlsym", {handle, name.Value(), 0U, 0U}) ==
          provider.Lookup("libOpenSLES.so", symbol)->Value());
    access.release(name, sizeof(symbol));
}

TEST_CASE("native VFS dladdr and proc maps retain file spelling without SONAME") {
    using namespace ogplay;
    FixtureProcess fixture;
    auto image = AppElf({"libMiXeD.so", "", runtime::kJniVersion1_6});
    Put32(image, 0x110U, 30U);  // Replace DT_SONAME with DT_FLAGS=0.
    Put32(image, 0x114U, 0U);
    fixture.filesystem.PutFile("/data/Files/libMiXeD.so", image, false);
    loader::ApkNativeLibraryInventory inventory{std::vector<loader::ApkNativeLibrary>{}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected);
    REQUIRE(NativeOpen(*fixture.process, "/DATA/FILES/LIBMIXED.SO") != 0U);
    const auto loaded = java.LoadPath("/data/files/libmixed.so", 7U);
    CHECK(loaded.canonical_path == "/data/Files/libMiXeD.so");
    CHECK(java.Records()[0].soname == "libMiXeD.so");
    const auto access = fixture.process->GuestMemoryAccess();
    const auto info = access.allocate(16U);
    const auto address = fixture.process->FindModuleExport(loaded.module_index, "JNI_OnLoad");
    REQUIRE(NativeDlCall(*fixture.process, "dladdr", {address.Value(), info.Value(), 0U, 0U}) == 1U);
    const auto path = memory::GuestAddress{ReadNativeWord(*fixture.process, info)};
    constexpr std::string_view expected = "/data/Files/libMiXeD.so";
    std::vector<std::byte> bytes(expected.size() + 1U);
    access.read(path, bytes);
    CHECK(std::string(reinterpret_cast<const char*>(bytes.data())) == expected);
    access.release(info, 16U);
    const auto fd = fixture.filesystem.Open("/proc/self/maps", {.read = true});
    std::string maps;
    std::array<std::byte, 4096> chunk{};
    for (;;) {
        const auto count = fixture.filesystem.Read(fd, chunk);
        if (!count) break;
        maps.append(reinterpret_cast<const char*>(chunk.data()), count);
    }
    fixture.filesystem.Close(fd);
    CHECK(maps.find(expected) != std::string::npos);
    CHECK(maps.find("/data/files/libmixed.so") == std::string::npos);
}

TEST_CASE("native dlopen matches an unloaded virtual SO by basename regardless of directory or APK files") {
    using namespace ogplay;
    FixtureProcess fixture;
    loader::ApkNativeLibraryInventory inventory{{Library("libGLESv2.so", AppElf({"libGLESv2.so", "", std::nullopt})),
                                                 Library("libGLESv3.so", AppElf({"libGLESv3.so", "", std::nullopt}))}};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader java(*fixture.process, selected, runtime::SelectBionicProfile(19), {});
    for (const std::string name :
         {"libEGL.so", "/vendor/lib/liblog.so", "/system/lib/egl/libOpenSLES.so", "lib/libandroid.so",
          "/system/vendor/lib/libjnigraphics.so", "libGLESv2.so", "/data/app-lib/libGLESv3.so"}) {
        CAPTURE(name);
        const auto basename = name.substr(name.rfind('/') + 1U);
        CHECK_FALSE(fixture.process->HasLoadedModule(basename));
        const auto handle = NativeOpen(*fixture.process, name);
        CHECK(handle != 0U);
        CHECK(fixture.process->HasLoadedModule(basename));
        CHECK(NativeOpen(*fixture.process, "/system/lib/" + basename) == handle);
    }
    const auto alias = NativeOpen(*fixture.process, "libGLESv3.so");
    const auto target = NativeOpen(*fixture.process, "libGLESv2.so");
    CHECK(alias != target);
    std::array<std::byte, 128> view_name{};
    const auto access = fixture.process->GuestMemoryAccess();
    access.read(memory::GuestAddress{alias}, view_name);
    CHECK(std::string(reinterpret_cast<const char*>(view_name.data())) == "libGLESv3.so");
    constexpr char symbol[] = "glGetString";
    const auto name = access.allocate(sizeof(symbol));
    access.write(name, std::as_bytes(std::span{symbol}));
    const auto address = NativeDlCall(*fixture.process, "dlsym", {alias, name.Value(), 0U, 0U});
    CHECK(address != 0U);
    CHECK(address == NativeDlCall(*fixture.process, "dlsym", {target, name.Value(), 0U, 0U}));
    access.release(name, sizeof(symbol));
    CHECK(NativeOpen(*fixture.process, "/vendor/lib/libabsent.so") == 0U);
    CHECK(fixture.process->ApplicationModuleCount() == 0U);
    CHECK(java.Records().empty());
}

TEST_CASE("native export lookup prefers a long name from a library loaded after a cached short hit") {
    using namespace ogplay;
    FixtureProcess fixture;
    const auto image = [](const std::string& soname, const std::string& name) {
        auto bytes = AppElf({soname, "", runtime::kJniVersion1_6, false});
        const std::string old = "JNI_OnLoad";
        const auto needle = std::as_bytes(std::span(old));
        const auto where = std::search(bytes.begin(), bytes.end(), needle.begin(), needle.end());
        REQUIRE(where != bytes.end());
        REQUIRE(name.size() <= old.size());
        std::fill(where, where + old.size(), std::byte{});
        for (std::size_t i = 0; i < name.size(); ++i)
            where[static_cast<std::ptrdiff_t>(i)] = static_cast<std::byte>(name[i]);
        Put32(bytes, 0x1008, name == "Java_A_f" ? 1U : 2U);
        return bytes;
    };
    loader::ApkNativeLibraryInventory inventory{{
        Library("libshort.so", image("libshort.so", "Java_A_f")),
        Library("liblong.so", image("liblong.so", "Java_A_f__")),
    }};
    const auto selected = loader::SelectApkNativeLibraries(inventory, loader::AndroidArmAbi::armeabi_v7a);
    runtime::NativeLibraryLoader libraries(*fixture.process, selected);
    runtime::NativeMethodBinding binding("A", "f", "()I");
    std::optional<runtime::JniObjectIdentity> identity;
    const auto call = [&] { return fixture.process->TryInvokeNative(binding, identity, {memory::GuestAddress{}}); };
    const auto expect = [&](std::uint32_t value) {
        const auto result = call();
        REQUIRE(result);
        CHECK(result->return_value == value);
    };

    CHECK_FALSE(call());
    const auto short_library = libraries.LoadLibrary("short", 7);
    const auto short_export = fixture.process->FindModuleExport(short_library.module_index, "Java_A_f");
    expect(1);
    expect(1);

    const auto long_library = libraries.LoadLibrary("long", 7);
    const auto long_export = fixture.process->FindModuleExport(long_library.module_index, "Java_A_f__");
    expect(2);
    expect(2);

    auto& registry = fixture.process->Natives();
    const auto owner = fixture.process->Classes().RegisterClass({"A", {}, {}, {}});
    CHECK_FALSE(registry.RegisterNative(owner, {"f", "()I", short_export}));
    expect(2);  // Mapping exists but the bridge has not published the class identity yet.
    identity = owner;
    expect(1);
    CHECK(registry.RegisterNative(owner, {"f", "()I", long_export}) == short_export);
    expect(2);
    const std::array methods{runtime::JniNativeMethod{"f", "()I", short_export}};
    registry.RegisterNatives(owner, methods);
    expect(1);
    CHECK(registry.UnregisterNatives(owner) == 1U);
    expect(2);
}
