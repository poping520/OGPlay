#include "runtime/integration/opensles_callback_queue.h"
#include "native_library_fixture.h"
#include "ogplay/session/android_app_process.h"
#include "ogplay/runtime/integration/dexvm_bridge.h"
#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "jni_string_fixture.h"
#include "ogplay/runtime/jni/host_copy_payload_provider.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "ogplay/audio/java_sound_pool.h"
#include "ogplay/base/byte_order.h"
#include "ogplay/base/logger.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/runtime/framework/framework_lifecycle.h"
#include "ogplay/runtime/framework/framework_locale.h"
#include "ogplay/runtime/jni/jni_array.h"
#include "ogplay/runtime/jni/jni_class_registry.h"
#include "ogplay/runtime/jni/jni_environment.h"
#include "ogplay/runtime/jni/jni_invocation.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "ogplay/runtime/jni/jni_object.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/modules/module_catalog.h"
#include "runtime/integration/nested_guest_cpu_pool.h"
#include "runtime/integration/api19_linker_view.h"

namespace {

void Put16(std::vector<std::byte>& bytes, const std::size_t offset, const std::uint16_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xffU);
    bytes[offset + 1] = static_cast<std::byte>(value >> 8U);
}

void Put32(std::vector<std::byte>& bytes, const std::size_t offset, const std::uint32_t value) {
    for (std::size_t index = 0; index < 4; ++index) {
        bytes[offset + index] = static_cast<std::byte>((value >> static_cast<unsigned>(index * 8U)) & 0xffU);
    }
}

[[nodiscard]] std::vector<std::byte> MinimalLibcElf() {
    std::vector<std::byte> bytes(0x300, std::byte{});
    bytes[0] = std::byte{0x7f};
    bytes[1] = std::byte{'E'};
    bytes[2] = std::byte{'L'};
    bytes[3] = std::byte{'F'};
    bytes[4] = std::byte{1};
    bytes[5] = std::byte{1};
    bytes[6] = std::byte{1};
    Put16(bytes, 16, 3);
    Put16(bytes, 18, 40);
    Put32(bytes, 20, 1);
    Put32(bytes, 28, 52);
    Put32(bytes, 36, 0x05000400U);
    Put16(bytes, 40, 52);
    Put16(bytes, 42, 32);
    Put16(bytes, 44, 2);
    Put32(bytes, 52, ogplay::loader::kElfProgramLoad);
    Put32(bytes, 60, 0x10000U);
    Put32(bytes, 68, 0x300);
    Put32(bytes, 72, 0x300);
    Put32(bytes, 76, 6);
    Put32(bytes, 80, 0x1000);
    Put32(bytes, 84, ogplay::loader::kElfProgramDynamic);
    Put32(bytes, 88, 0x100);
    Put32(bytes, 92, 0x10100U);
    Put32(bytes, 100, 56);
    Put32(bytes, 104, 56);
    Put32(bytes, 108, 6);
    Put32(bytes, 112, 4);
    Put32(bytes, 0x100, ogplay::loader::kElfDynamicStringTable);
    Put32(bytes, 0x104, 0x10160U);
    Put32(bytes, 0x108, ogplay::loader::kElfDynamicStringTableSize);
    Put32(bytes, 0x10c, 34);
    Put32(bytes, 0x110, ogplay::loader::kElfDynamicSoname);
    Put32(bytes, 0x114, 1);
    Put32(bytes, 0x118, ogplay::loader::kElfDynamicHash);
    Put32(bytes, 0x11c, 0x10190U);
    Put32(bytes, 0x120, ogplay::loader::kElfDynamicSymbolTable);
    Put32(bytes, 0x124, 0x101b0U);
    Put32(bytes, 0x128, ogplay::loader::kElfDynamicSymbolEntrySize);
    Put32(bytes, 0x12c, 16);
    const char strings[] = "\0libc.so\0__system_property_area__\0";
    for (std::size_t index = 0; index < sizeof(strings); ++index) {
        bytes[0x160 + index] = static_cast<std::byte>(strings[index]);
    }
    Put32(bytes, 0x190, 1);
    Put32(bytes, 0x194, 2);
    Put32(bytes, 0x198, 1);
    Put32(bytes, 0x19c, 0);
    Put32(bytes, 0x1c0, 9);
    Put32(bytes, 0x1c4, 0x10200U);
    Put32(bytes, 0x1c8, 4);
    bytes[0x1cc] = std::byte{0x11};
    Put16(bytes, 0x1ce, 1);
    return bytes;
}

constexpr std::uint32_t kOpenSlesFixtureBase = 0x10010000U;
constexpr std::uint32_t kOpenSlesCallbackOffset = 0x1000U;
constexpr std::uint32_t kOpenSlesRead32Offset = 0x1080U;
constexpr std::uint32_t kOpenSlesWrite32Offset = 0x1090U;
constexpr std::uint32_t kOpenSlesSourceOffset = 0x500U;
constexpr std::uint32_t kOpenSlesBufferQueueLocatorOffset = 0x510U;
constexpr std::uint32_t kOpenSlesPcmFormatOffset = 0x520U;
constexpr std::uint32_t kOpenSlesSinkOffset = 0x540U;
constexpr std::uint32_t kOpenSlesOutputMixLocatorOffset = 0x550U;
constexpr std::uint32_t kOpenSlesEngineResultOffset = 0x560U;
constexpr std::uint32_t kOpenSlesMixResultOffset = 0x564U;
constexpr std::uint32_t kOpenSlesPlayerResultOffset = 0x568U;
constexpr std::uint32_t kOpenSlesFirstPcmOffset = 0x580U;
constexpr std::uint32_t kOpenSlesSecondPcmOffset = 0x590U;
constexpr std::uint32_t kOpenSlesCallbackMarkerOffset = 0x5a0U;
constexpr std::uint32_t kOpenSlesCallbackTlsOffset = 0x5a4U;

[[nodiscard]] std::uint32_t OpenSlesFixtureAddress(const std::uint32_t offset) {
    return kOpenSlesFixtureBase + offset;
}

[[nodiscard]] std::uint32_t OpenSlesThunk(const std::string_view name) {
    const auto* module =
        ogplay::runtime::AndroidBoundaryCatalog(ogplay::runtime::AndroidApi::api19).FindModule("libOpenSLES.so");
    if (module == nullptr) {
        throw std::runtime_error("OpenSL fixture cannot find module catalog");
    }
    const auto found = std::ranges::find(module->exports, name, &ogplay::runtime::BoundaryExportDescriptor::name);
    if (found == module->exports.end() || found->kind == ogplay::runtime::BoundaryExportKind::public_data) {
        throw std::runtime_error("OpenSL fixture cannot find callable " + std::string(name));
    }
    return found->address.Value();
}

constexpr std::uint32_t kLibdlFixtureBase = 0x10011000U;
constexpr std::uint32_t kLibdlLibhglOffset = 0x700U;
constexpr std::uint32_t kLibdlGlCreateShaderOffset = 0x720U;
constexpr std::uint32_t kLibdlEglGetProcAddressOffset = 0x740U;
constexpr std::uint32_t kLibdlMemcpyOffset = 0x770U;
constexpr std::uint32_t kLibdlPropertyAreaOffset = 0x790U;
constexpr std::uint32_t kLibdlMissingOffset = 0x7c0U;
constexpr std::uint32_t kLibdlGles1Offset = 0x7e0U;
constexpr std::uint32_t kLibdlGlVertexPointerOffset = 0x810U;

[[nodiscard]] std::uint32_t LibdlFixtureAddress(const std::uint32_t offset) {
    return kLibdlFixtureBase + offset;
}

[[nodiscard]] std::vector<std::byte> LibdlDefaultLibcElf() {
    auto bytes = MinimalLibcElf();
    bytes.resize(0x2000U, std::byte{});
    Put16(bytes, 44U, 4U);
    Put32(bytes, 68U, 0x1000U);
    Put32(bytes, 72U, 0x1000U);
    Put32(bytes, 76U, 6U);
    Put32(bytes, 116U, ogplay::loader::kElfProgramLoad);
    Put32(bytes, 120U, 0x1000U);
    Put32(bytes, 124U, 0x11000U);
    Put32(bytes, 128U, 0U);
    Put32(bytes, 132U, 0x1000U);
    Put32(bytes, 136U, 0x1000U);
    Put32(bytes, 140U, 5U);
    Put32(bytes, 144U, 0x1000U);
    Put32(bytes, 148U, ogplay::loader::kElfProgramArmExidx);
    Put32(bytes, 152U, 0x900U);
    Put32(bytes, 156U, 0x10900U);
    Put32(bytes, 160U, 0U);
    Put32(bytes, 164U, 16U);
    Put32(bytes, 168U, 16U);
    Put32(bytes, 172U, 4U);
    Put32(bytes, 176U, 4U);
    const auto put_string = [&](const std::uint32_t offset, const std::string_view text) {
        for (std::size_t index = 0; index < text.size(); ++index) {
            bytes[0x1000U + offset + index] = static_cast<std::byte>(static_cast<unsigned char>(text[index]));
        }
    };
    put_string(kLibdlLibhglOffset, "libhgl.so");
    put_string(kLibdlGlCreateShaderOffset, "glCreateShader");
    put_string(kLibdlEglGetProcAddressOffset, "eglGetProcAddress");
    put_string(kLibdlMemcpyOffset, "memcpy");
    put_string(kLibdlPropertyAreaOffset, "__system_property_area__");
    put_string(kLibdlMissingOffset, "missing_symbol");
    put_string(kLibdlGles1Offset, "libGLESv1_CM.so");
    put_string(kLibdlGlVertexPointerOffset, "glVertexPointer");
    return bytes;
}

[[nodiscard]] std::vector<std::byte> OpenSlesCallbackLibcElf() {
    auto bytes = MinimalLibcElf();
    bytes.resize(0x2000U, std::byte{});
    Put16(bytes, 44U, 3U);
    Put32(bytes, 68U, 0x1000U);
    Put32(bytes, 72U, 0x1000U);
    Put32(bytes, 76U, 6U);
    Put32(bytes, 116U, ogplay::loader::kElfProgramLoad);
    Put32(bytes, 120U, 0x1000U);
    Put32(bytes, 124U, 0x11000U);
    Put32(bytes, 128U, 0U);
    Put32(bytes, 132U, 0x1000U);
    Put32(bytes, 136U, 0x1000U);
    Put32(bytes, 140U, 5U);
    Put32(bytes, 144U, 0x1000U);

    const auto callback = kOpenSlesCallbackOffset;
    Put32(bytes, callback + 0U, 0xe92d4000U);   // push {lr}
    Put32(bytes, callback + 4U, 0xe59f1024U);   // ldr r1, [pc, #36]
    Put32(bytes, callback + 8U, 0xe3a02004U);   // mov r2, #4
    Put32(bytes, callback + 12U, 0xe59f3020U);  // ldr r3, [pc, #32]
    Put32(bytes, callback + 16U, 0xe12fff33U);  // blx r3
    Put32(bytes, callback + 20U, 0xee1d2f70U);  // mrc p15,0,r2,c13,c0,3
    Put32(bytes, callback + 24U, 0xe59f1018U);  // ldr r1, [pc, #24]
    Put32(bytes, callback + 28U, 0xe3a03001U);  // mov r3, #1
    Put32(bytes, callback + 32U, 0xe5813000U);  // str r3, [r1]
    Put32(bytes, callback + 36U, 0xe59f1010U);  // ldr r1, [pc, #16]
    Put32(bytes, callback + 40U, 0xe5812000U);  // str r2, [r1]
    Put32(bytes, callback + 44U, 0xe8bd8000U);  // pop {pc}
    Put32(bytes, callback + 48U, OpenSlesFixtureAddress(kOpenSlesSecondPcmOffset));
    Put32(bytes, callback + 52U, OpenSlesThunk("$BufferQueue.Enqueue"));
    Put32(bytes, callback + 56U, OpenSlesFixtureAddress(kOpenSlesCallbackMarkerOffset));
    Put32(bytes, callback + 60U, OpenSlesFixtureAddress(kOpenSlesCallbackTlsOffset));

    Put32(bytes, kOpenSlesRead32Offset + 0U, 0xe5900000U);   // ldr r0, [r0]
    Put32(bytes, kOpenSlesRead32Offset + 4U, 0xe12fff1eU);   // bx lr
    Put32(bytes, kOpenSlesWrite32Offset + 0U, 0xe5801000U);  // str r1, [r0]
    Put32(bytes, kOpenSlesWrite32Offset + 4U, 0xe3a00000U);  // mov r0, #0
    Put32(bytes, kOpenSlesWrite32Offset + 8U, 0xe12fff1eU);  // bx lr

    Put32(bytes, kOpenSlesSourceOffset, OpenSlesFixtureAddress(kOpenSlesBufferQueueLocatorOffset));
    Put32(bytes, kOpenSlesSourceOffset + 4U, OpenSlesFixtureAddress(kOpenSlesPcmFormatOffset));
    Put32(bytes, kOpenSlesBufferQueueLocatorOffset, 0x800007bdU);
    Put32(bytes, kOpenSlesBufferQueueLocatorOffset + 4U, 1U);
    Put32(bytes, kOpenSlesPcmFormatOffset, 2U);
    Put32(bytes, kOpenSlesPcmFormatOffset + 4U, 1U);
    Put32(bytes, kOpenSlesPcmFormatOffset + 8U, 48000000U);
    Put32(bytes, kOpenSlesPcmFormatOffset + 12U, 16U);
    Put32(bytes, kOpenSlesPcmFormatOffset + 16U, 16U);
    Put32(bytes, kOpenSlesPcmFormatOffset + 20U, 4U);
    Put32(bytes, kOpenSlesPcmFormatOffset + 24U, 2U);
    Put32(bytes, kOpenSlesSinkOffset, OpenSlesFixtureAddress(kOpenSlesOutputMixLocatorOffset));
    Put32(bytes, kOpenSlesSinkOffset + 4U, 0U);
    Put32(bytes, kOpenSlesOutputMixLocatorOffset, 4U);
    Put32(bytes, kOpenSlesOutputMixLocatorOffset + 4U, 0U);
    Put16(bytes, kOpenSlesFirstPcmOffset + 0U, 1000U);
    Put16(bytes, kOpenSlesFirstPcmOffset + 2U, 2000U);
    Put16(bytes, kOpenSlesSecondPcmOffset + 0U, 3000U);
    Put16(bytes, kOpenSlesSecondPcmOffset + 2U, 4000U);
    return bytes;
}

[[nodiscard]] std::vector<std::byte> ReadAudioFixture() {
    const auto path = std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/audio/short-vorbis.ogg";
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open audio fixture");
    const std::vector<char> bytes{std::istreambuf_iterator<char>{input}, {}};
    std::vector<std::byte> result;
    result.reserve(bytes.size());
    for (const auto value : bytes) {
        result.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    }
    return result;
}

[[nodiscard]] std::string ReadVfsText(ogplay::runtime::VirtualFileSystem& filesystem, const std::string_view path) {
    const auto descriptor = filesystem.Open(path, {.read = true});
    const auto size = filesystem.DescriptorInfo(descriptor).size;
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    const auto read = filesystem.Read(descriptor, bytes);
    filesystem.Close(descriptor);
    return {reinterpret_cast<const char*>(bytes.data()), read};
}

[[nodiscard]] std::uint32_t ProcMemoryValue(const std::string_view meminfo, const std::string_view prefix) {
    auto position = meminfo.find(prefix);
    if (position == std::string_view::npos || (position != 0U && meminfo[position - 1U] != '\n')) {
        throw std::runtime_error("proc memory line is missing");
    }
    position += prefix.size();
    while (position < meminfo.size() && meminfo[position] == ' ')
        ++position;
    const auto end = meminfo.find(' ', position);
    return static_cast<std::uint32_t>(std::stoul(std::string{meminfo.substr(position, end - position)}));
}

}  // namespace

TEST_CASE("nested guest CPU pool reuses CPUs by thread and depth") {
    ogplay::memory::AddressSpace memory;
    ogplay::memory::CheckedMemoryBus bus(memory);
    auto context = std::make_shared<ogplay::cpu::GuestExecutionContext>(4U);
    std::size_t configured{};
    ogplay::runtime::detail::NestedGuestCpuPool pool(bus, context, [&](ogplay::cpu::GuestCpu&) { ++configured; });

    ogplay::cpu::A32State first_state;
    first_state.SetThreadId(17U);
    first_state.SetThreadPointer(ogplay::memory::GuestAddress{0x12340000U});
    first_state.SetRegister(ogplay::cpu::CoreRegister::r0, 1U);
    auto* const first = &pool.Acquire(17U, 0U, first_state);

    ogplay::cpu::A32State second_state;
    second_state.SetThreadId(17U);
    second_state.SetThreadPointer(ogplay::memory::GuestAddress{0x12340000U});
    second_state.SetRegister(ogplay::cpu::CoreRegister::r0, 2U);
    auto* const reused = &pool.Acquire(17U, 0U, second_state);
    CHECK(reused == first);
    CHECK(reused->GetState().Register(ogplay::cpu::CoreRegister::r0) == 2U);

    auto* const deeper = &pool.Acquire(17U, 1U, second_state);
    CHECK(deeper != first);
    CHECK(configured == 2U);
    CHECK(pool.Stats().instances == 2U);
    CHECK(pool.Stats().reuses == 1U);

    pool.ReleaseThread(17U);
    CHECK(pool.Stats().instances == 0U);
}

TEST_CASE("Android guest process starts and stops without an application ELF") {
    auto libc = LibdlDefaultLibcElf();
    // A minimal ARM syscall thunk exercises the process-owned dispatcher/ledger.
    Put32(libc, 0x1000, 0xe3a070b2U);  // mov r7, #178 (rt_sigqueueinfo, declared but unbound)
    Put32(libc, 0x1004, 0xef000000U);  // svc #0
    Put32(libc, 0x1008, 0xe12fff1eU);  // bx lr

    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});

    CHECK(process->Invoke({ogplay::memory::GuestAddress{0x10011000U}}).return_value == static_cast<std::uint32_t>(-38));
    const auto hits = process->Unimplemented();
    REQUIRE(hits.size() == 1);
    CHECK(hits[0].id == "syscall.rt_sigqueueinfo");
    CHECK(hits[0].count == 1);
    const auto try_hits = process->TryUnimplemented();
    REQUIRE(try_hits.has_value());
    REQUIRE(try_hits->size() == 1);
    CHECK(try_hits->front().id == hits.front().id);
    CHECK(process->TryUnimplemented(0)->empty());

    CHECK(process->Running());
    CHECK(process->ApplicationModuleCount() == 0);
    CHECK(process->LoadedGuestModuleCount() == 1);
    CHECK(process->GuestEnvironment().Value() != 0);
    CHECK(process->GuestJavaVm().Value() != 0);
    CHECK(process->AttachedJniThreadCount() == 1);
    constexpr std::string_view expected_meminfo = "MemTotal:        1048576 kB\n"
                                                  "MemFree:          524288 kB\n"
                                                  "Buffers:               0 kB\n"
                                                  "Cached:           262144 kB\n"
                                                  "SwapCached:            0 kB\n"
                                                  "SwapTotal:             0 kB\n"
                                                  "SwapFree:              0 kB\n";
    CHECK(ReadVfsText(filesystem, "/proc/meminfo") == expected_meminfo);
    CHECK_THROWS_AS(static_cast<void>(filesystem.Open("/proc/meminfo", {.write = true})), ogplay::runtime::VfsError);
    std::array<std::int16_t, 16> silent{};
    CHECK(process->RenderStereoAudio(silent, 48000U) == 8U);
    CHECK(std::ranges::all_of(silent, [](const auto sample) { return sample == 0; }));
    process->SetAuxiliaryAudioMix([](const std::span<std::int64_t> accumulator, const std::uint32_t) {
        if (!accumulator.empty()) accumulator[0] = 1234;
    });
    CHECK(process->RenderStereoAudio(silent, 48000U) == 8U);
    CHECK(silent[0] == 1234);

    process->Stop();
    CHECK_FALSE(process->Running());
    CHECK(process->AttachedJniThreadCount() == 0);
    CHECK(process->LoadedGuestModuleCount() == 1);
    process->Stop();
}

TEST_CASE("VFS-05 cmdline follows ROM setArgV0 and freezes each open") {
    using namespace ogplay::runtime::dexvm;
    ogplay::test::native_library::OrchestratedApp fixture{"fixture.LauncherActivity", true, false};
    auto& filesystem = fixture.filesystem;
    const auto original = fixture.app->NativeProcess().VirtualProcesses().ApplicationName();
    CHECK(ReadVfsText(filesystem, "/proc/self/cmdline") == original + '\0');
    CHECK(original == fixture.context->package_name);
    fixture.app->StartApplication();
    const auto frozen = filesystem.Open("/proc/self/cmdline", {.read = true});
    fixture.RunOnMainThread([&] {
        auto& vm = fixture.app->DexVm().Vm();
        const auto cls = vm.Linker().ResolveDescriptor("Landroid/os/Process;");
        const auto method = vm.Linker().FindDirectMethod(cls, "setArgV0", "(Ljava/lang/String;)V");
        REQUIRE(method.has_value());
        const auto name = vm.NewStringUtf8("fixture:worker");
        const auto root = vm.ProtectReferences(std::array{name});
        REQUIRE_FALSE(vm.Call(*method, std::array{VmValue::Ref(name)}).exception.IsValid());
    });
    CHECK(fixture.app->NativeProcess().VirtualProcesses().ApplicationName() == "fixture:worker");
    const auto changed = std::string{"fixture:worker"} + '\0';
    CHECK(ReadVfsText(filesystem, "/proc/self/cmdline") == changed);
    CHECK(ReadVfsText(filesystem, "/proc/" + std::to_string(ogplay::runtime::kGuestProcessId) + "/cmdline") == changed);
    std::vector<std::byte> bytes(original.size() + 1);
    REQUIRE(filesystem.Read(frozen, bytes) == bytes.size());
    CHECK(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()) == original + '\0');
    filesystem.Close(frozen);
    fixture.RunOnMainThread([&] {
        auto& vm = fixture.app->DexVm().Vm();
        const auto cls = vm.Linker().ResolveDescriptor("Landroid/os/Process;");
        const auto method = vm.Linker().FindDirectMethod(cls, "setArgV0", "(Ljava/lang/String;)V");
        REQUIRE(method.has_value());
        const auto name = vm.NewStringUtf8(std::string(5000, 'n'));
        const auto root = vm.ProtectReferences(std::array{name});
        REQUIRE_FALSE(vm.Call(*method, std::array{VmValue::Ref(name)}).exception.IsValid());
    });
    CHECK(ReadVfsText(filesystem, "/proc/self/cmdline") == std::string(4095, 'n') + '\0');
}

TEST_CASE("VFS-05 proc self limits matches the API 19 rlimits") {
    ogplay::test::native_library::OrchestratedApp fixture{"fixture.LauncherActivity", true, false};
    const auto text = ReadVfsText(fixture.filesystem, "/proc/self/limits");
    CHECK(text.starts_with("Limit                     Soft Limit           Hard Limit           Units     \n"
                           "Max cpu time              unlimited            unlimited            seconds   \n"));
    CHECK(text.find("\nMax open files            1024                 4096                 files     \n") !=
          std::string::npos);
    CHECK(text.find("\nMax nice priority         40                   40                   \n") != std::string::npos);
    CHECK(std::ranges::count(text, '\n') == 17);
    CHECK(ReadVfsText(fixture.filesystem, "/proc/" + std::to_string(ogplay::runtime::kGuestProcessId) + "/limits") ==
          text);
}

TEST_CASE("inotify session proc limits are read only and retire with process") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});
    for (const auto& [name, value] : std::array<std::pair<const char*, const char*>, 3>{
             {{"max_user_instances", "128\n"}, {"max_user_watches", "8192\n"}, {"max_queued_events", "16384\n"}}}) {
        const auto path = "/proc/sys/fs/inotify/" + std::string(name);
        CHECK(ReadVfsText(filesystem, path) == value);
        CHECK_FALSE(filesystem.Stat(path).writable);
        CHECK_THROWS_AS(static_cast<void>(filesystem.Open(path, {.write = true})), ogplay::runtime::VfsError);
    }
    const auto fd = filesystem.Open("/proc/sys/fs/inotify/max_user_instances", {.read = true});
    process.reset();
    CHECK_THROWS_AS(static_cast<void>(filesystem.Stat("/proc/sys/fs/inotify/max_user_instances")),
                    ogplay::runtime::VfsError);
    std::array<std::byte, 4> bytes;
    CHECK(filesystem.Read(fd, bytes) == 4);
    filesystem.Close(fd);
}

TEST_CASE("VFS-05 guest file mmap publishes path offset and disappears after munmap") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});
    filesystem.PutFile("/data/app/fixture-1.apk", std::vector<std::byte>(8192), false);
    const auto fd = filesystem.Open("/data/app/fixture-1.apk", {.read = true});
    const auto info = filesystem.DescriptorInfo(fd);
    const auto& api = process->MemoryMappings();
    const auto result = api.map({ogplay::memory::GuestAddress{}, 4096, 1, 1, fd, 1});
    REQUIRE(result > 0);
    filesystem.Close(fd);
    const auto maps = ReadVfsText(filesystem, "/proc/self/maps");
    CHECK(maps.find("r--s 00001000 00:02 " + std::to_string(info.inode) + " /data/app/fixture-1.apk\n") !=
          std::string::npos);
    REQUIRE(api.unmap(ogplay::memory::GuestAddress{static_cast<std::uint32_t>(result)}, 4096) == 0);
    CHECK(ReadVfsText(filesystem, "/proc/self/maps").find("/data/app/fixture-1.apk") == std::string::npos);
}

TEST_CASE("VFS-05 guest proc maps exposes actual address space and retires with process") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});
    CHECK(filesystem.Stat("/proc/self/maps").size == 0);
    const auto fd = filesystem.Open("/proc/self/maps", {.read = true});
    const auto cmdline_fd = filesystem.Open("/proc/self/cmdline", {.read = true});
    std::string maps;
    std::array<std::byte, 17> chunk{};
    for (;;) {
        const auto count = filesystem.Read(fd, chunk);
        if (count == 0) break;
        maps.append(reinterpret_cast<const char*>(chunk.data()), count);
    }
    CHECK(maps.find("10010000-10011000 rw-p 00000000 00:00 0 /system/lib/libc.so") != std::string::npos);
    CHECK(ReadVfsText(filesystem, "/proc/" + std::to_string(ogplay::runtime::kGuestProcessId) + "/maps") == maps);
    CHECK(maps.find("6b000000-6b400000 rw-p") != std::string::npos);
    CHECK(maps.find("00:00 0\n") != std::string::npos);
    CHECK_THROWS_AS(static_cast<void>(filesystem.Open("/proc/self/maps", {.write = true})), ogplay::runtime::VfsError);
    process->Stop();
    process.reset();
    CHECK_THROWS_AS(static_cast<void>(filesystem.Stat("/proc/self/maps")), ogplay::runtime::VfsError);
    CHECK(filesystem.Seek(fd, 0, ogplay::runtime::VfsSeekWhence::begin) == 0);
    CHECK(filesystem.Read(fd, chunk) > 0);
    filesystem.Close(fd);
    CHECK_THROWS_AS(static_cast<void>(filesystem.Stat("/proc/self/cmdline")), ogplay::runtime::VfsError);
    CHECK(filesystem.Read(cmdline_fd, chunk) == std::string_view{"app_process"}.size() + 1);
    filesystem.Close(cmdline_fd);
}

TEST_CASE("Android guest proc memory values come from injected facts") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    ogplay::runtime::AndroidGuestProcessRequest request{19, std::span{&module, 1}, {}, 64, 36, 1000,
                                                        1,  &filesystem,           {}};
    request.proc_facts = {1998156U, 966564U};
    request.proc_facts.memory_cached_kb = 586872U;
    request.proc_facts.memory_buffers_kb = 42304U;
    auto process = ogplay::runtime::AndroidGuestProcess::Start(request);

    const auto meminfo = ReadVfsText(filesystem, "/proc/meminfo");
    CHECK(ProcMemoryValue(meminfo, "MemTotal:") == request.proc_facts.memory_total_kb);
    CHECK(ProcMemoryValue(meminfo, "MemFree:") == request.proc_facts.memory_free_kb);
    CHECK(ProcMemoryValue(meminfo, "Buffers:") == 42304U);
    CHECK(ProcMemoryValue(meminfo, "Cached:") == 586872U);
    CHECK(process->MemorySnapshot().TotalBytes() == UINT64_C(1998156) * 1024U);
    CHECK(process->MemorySnapshot().AvailableBytes() == UINT64_C(1553436) * 1024U);
    CHECK(ProcMemoryValue(meminfo, "SwapCached:") == 0U);
    CHECK(ProcMemoryValue(meminfo, "SwapTotal:") == 0U);
    CHECK(ProcMemoryValue(meminfo, "SwapFree:") == 0U);
    process->Stop();
}

TEST_CASE("Android guest proc installation preserves a matching snapshot and rejects conflicts") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    const auto existing = ogplay::runtime::MakeGuestMemorySnapshot({}).ProcText();
    filesystem.PutFile("/proc/meminfo", std::as_bytes(std::span{existing.data(), existing.size()}), false);
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});
    CHECK(ReadVfsText(filesystem, "/proc/meminfo") == existing);
    CHECK(ReadVfsText(filesystem, "/proc/cpuinfo").find("processor\t: 0") != std::string::npos);
    process->Stop();
    ogplay::runtime::VirtualFileSystem conflict;
    constexpr std::string_view stale = "explicit conflicting snapshot\n";
    conflict.PutFile("/proc/meminfo", std::as_bytes(std::span{stale.data(), stale.size()}), false);
    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestProcess::Start(
                             {19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &conflict, {}})),
                         "guest proc memory snapshot conflicts with configured facts",
                         ogplay::runtime::AndroidGuestProcessError);
}

TEST_CASE("Android guest process rejects invalid proc facts") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem zero_total_filesystem;
    ogplay::runtime::AndroidGuestProcessRequest zero_total{19, std::span{&module, 1},  {}, 64, 36, 1000,
                                                           1,  &zero_total_filesystem, {}};
    zero_total.proc_facts = {0U, 0U};
    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestProcess::Start(zero_total)),
                         "Android guest proc facts are invalid", ogplay::runtime::AndroidGuestProcessError);

    ogplay::runtime::VirtualFileSystem excess_free_filesystem;
    auto excess_free = zero_total;
    excess_free.filesystem = &excess_free_filesystem;
    excess_free.proc_facts = {1024U, 1025U};
    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestProcess::Start(excess_free)),
                         "Android guest proc facts are invalid", ogplay::runtime::AndroidGuestProcessError);
    auto excess_cached = excess_free;
    excess_cached.proc_facts.memory_free_kb = 512;
    excess_cached.proc_facts.memory_cached_kb = 513;
    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestProcess::Start(excess_cached)),
                         "Android guest proc facts are invalid", ogplay::runtime::AndroidGuestProcessError);
    auto invalid_pressure = excess_free;
    invalid_pressure.proc_facts = {};
    invalid_pressure.proc_facts.memory_pressure.home_kb = 1;
    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestProcess::Start(invalid_pressure)),
                         "Android guest proc facts are invalid", ogplay::runtime::AndroidGuestProcessError);
}

TEST_CASE("Android process observes native clone failure without another guest invocation") {
    auto libc = LibdlDefaultLibcElf();
    const auto* android =
        ogplay::runtime::AndroidBoundaryCatalog(ogplay::runtime::AndroidApi::api19).FindModule("libandroid.so");
    REQUIRE(android != nullptr);
    const auto wake =
        std::ranges::find(android->exports, "ALooper_wake", &ogplay::runtime::BoundaryExportDescriptor::name);
    REQUIRE(wake != android->exports.end());
    // Only the real clone child calls ALooper_wake with an invalid null identity.
    const std::array code{0xe3000f00U,
                          0xe3400005U,
                          0xe59f1018U,
                          0xe3a02000U,
                          0xe3a03000U,
                          0xe3a07078U,
                          0xef000000U,
                          0xe3500000U,
                          0x0a000001U,
                          0xe12fff1eU,
                          0x10010800U,
                          0xe51ff004U,
                          wake->address.Value() | 1U};
    for (std::size_t index = 0; index < code.size(); ++index)
        Put32(libc, 0x1000U + index * 4U, code[index]);
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    ogplay::runtime::AndroidGuestProcessRequest request{19, std::span{&module, 1}, {}, 64, 36, 100000,
                                                        1,  &filesystem,           {}};
    SUBCASE("fast boundary") {}
    SUBCASE("slow boundary") {
        request.guest_call_slice_observer = [](std::uint64_t) {};
    }
    SUBCASE("owner observer with fast clone boundary") {
        const auto owner = std::this_thread::get_id();
        request.guest_call_slice_observer_thread = owner;
        request.guest_call_slice_observer = [owner](std::uint64_t) {
            if (std::this_thread::get_id() != owner)
                throw std::logic_error("external observer escaped its host thread");
        };
    }
    auto process = ogplay::runtime::AndroidGuestProcess::Start(request);
    CHECK_NOTHROW(process->RethrowAsyncFailure());
    std::string invocation_failure;
    try {
        const auto result = process->Invoke({ogplay::memory::GuestAddress{kLibdlFixtureBase}});
        REQUIRE(result.return_value > 1U);
        REQUIRE(result.return_value < 0x80000000U);
    } catch (const std::exception& error) {
        // The child can fail before the parent's invocation returns.
        invocation_failure = error.what();
    }
    std::string failure;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (failure.empty() && std::chrono::steady_clock::now() < deadline) {
        try {
            process->RethrowAsyncFailure();
        } catch (const std::exception& error) {
            failure = error.what();
        }
        std::this_thread::yield();
    }
    INFO(invocation_failure);
    REQUIRE_FALSE(failure.empty());
    CHECK(failure.starts_with("ALooper is stale or unregistered\n"));
    CHECK_THROWS_WITH(process->RethrowAsyncFailure(), failure.c_str());
    auto session = ogplay::runtime::AndroidGuestCallSession::AdoptProcess(std::move(process));
    CHECK_THROWS_WITH(session->RethrowAsyncFailure(), failure.c_str());
    CHECK_THROWS_WITH(session->RethrowAsyncFailure(), failure.c_str());
}

TEST_CASE("OpenSL buffer callback runs on its guest thread and re-enqueues") {
    auto libc = OpenSlesCallbackLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    ogplay::runtime::AndroidBoundaryOptions options;
    options.open_sles_pcm_device = {1024U, 48000U};
    auto process = ogplay::runtime::AndroidGuestProcess::Start(
        {19, std::span{&module, 1}, {}, 64, 36, 100000, 1, &filesystem, {}, std::nullopt, options});

    const auto invoke = [&](const std::uint32_t target, const std::array<std::uint32_t, 4> registers,
                            const std::span<const std::uint32_t> stack) {
        return process->Invoke({ogplay::memory::GuestAddress{target}, registers, stack}).return_value;
    };
    const auto read_guest = [&](const std::uint32_t address) {
        return invoke(OpenSlesFixtureAddress(kOpenSlesRead32Offset), {address, 0U, 0U, 0U}, {});
    };
    const auto write_guest = [&](const std::uint32_t address, const std::uint32_t value) {
        CHECK(invoke(OpenSlesFixtureAddress(kOpenSlesWrite32Offset), {address, value, 0U, 0U}, {}) == 0U);
    };

    const std::array<std::uint32_t, 2> create_engine_stack{};
    CHECK(invoke(OpenSlesThunk("slCreateEngine"), {OpenSlesFixtureAddress(kOpenSlesEngineResultOffset), 0U, 0U, 0U},
                 create_engine_stack) == 0U);
    const auto engine = read_guest(OpenSlesFixtureAddress(kOpenSlesEngineResultOffset));
    REQUIRE(engine != 0U);
    CHECK(invoke(OpenSlesThunk("$Object.Realize"), {engine, 0U, 0U, 0U}, {}) == 0U);

    const std::array<std::uint32_t, 2> create_mix_stack{};
    CHECK(invoke(OpenSlesThunk("$Engine.CreateOutputMix"),
                 {engine + 4U, OpenSlesFixtureAddress(kOpenSlesMixResultOffset), 0U, 0U}, create_mix_stack) == 0U);
    const auto mix = read_guest(OpenSlesFixtureAddress(kOpenSlesMixResultOffset));
    REQUIRE(mix != 0U);
    CHECK(invoke(OpenSlesThunk("$Object.Realize"), {mix, 0U, 0U, 0U}, {}) == 0U);
    write_guest(OpenSlesFixtureAddress(kOpenSlesOutputMixLocatorOffset) + 4U, mix);

    const std::array<std::uint32_t, 4> create_player_stack{};
    CHECK(invoke(OpenSlesThunk("$Engine.CreateAudioPlayer"),
                 {engine + 4U, OpenSlesFixtureAddress(kOpenSlesPlayerResultOffset),
                  OpenSlesFixtureAddress(kOpenSlesSourceOffset), OpenSlesFixtureAddress(kOpenSlesSinkOffset)},
                 create_player_stack) == 0U);
    const auto player = read_guest(OpenSlesFixtureAddress(kOpenSlesPlayerResultOffset));
    REQUIRE(player != 0U);
    CHECK(invoke(OpenSlesThunk("$Object.Realize"), {player, 0U, 0U, 0U}, {}) == 0U);

    const auto queue = player + 8U;
    CHECK(invoke(OpenSlesThunk("$BufferQueue.RegisterCallback"),
                 {queue, OpenSlesFixtureAddress(kOpenSlesCallbackOffset), 0x51e5U, 0U}, {}) == 0U);
    CHECK(invoke(OpenSlesThunk("$BufferQueue.Enqueue"),
                 {queue, OpenSlesFixtureAddress(kOpenSlesFirstPcmOffset), 4U, 0U}, {}) == 0U);
    CHECK(invoke(OpenSlesThunk("$Play.SetPlayState"), {player + 4U, 3U, 0U, 0U}, {}) == 0U);

    std::array<std::int16_t, 4> first{};
    CHECK(process->RenderStereoAudio(first, 48000U) == 2U);
    CHECK(first == std::array<std::int16_t, 4>{1000, 1000, 2000, 2000});

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (read_guest(OpenSlesFixtureAddress(kOpenSlesCallbackMarkerOffset)) == 0U &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    REQUIRE(read_guest(OpenSlesFixtureAddress(kOpenSlesCallbackMarkerOffset)) == 1U);
    CHECK(read_guest(OpenSlesFixtureAddress(kOpenSlesCallbackTlsOffset)) == 0x71a00000U);
    CHECK(process->AttachedJniThreadCount() == 1U);

    std::array<std::int16_t, 4> second{};
    CHECK(process->RenderStereoAudio(second, 48000U) == 2U);
    CHECK(second == std::array<std::int16_t, 4>{3000, 3000, 4000, 4000});
    process->Stop();
}

TEST_CASE("libdl process service exposes RTLD_DEFAULT and the host GL alias") {
    auto libc = LibdlDefaultLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});

    const auto hle_symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols(ogplay::runtime::AndroidApi::api19);
    const auto hle_address = [&](const std::string_view library, const std::string_view symbol) {
        const auto found = std::ranges::find_if(hle_symbols, [&](const ogplay::runtime::BionicHleSymbol& entry) {
            return entry.library == library && entry.symbol == symbol;
        });
        REQUIRE(found != hle_symbols.end());
        return found->address.Value();
    };
    const auto invoke = [&](const std::string_view entry, const std::array<std::uint32_t, 4> registers) {
        return process->Invoke({ogplay::memory::GuestAddress{hle_address("libdl.so", entry)}, registers, {}})
            .return_value;
    };

    // dlopen(nullptr) is the process-wide pseudo-handle, not a fresh open of
    // the root module.
    CHECK(invoke("dlopen", {0U, 2U, 0U, 0U}) == 0xffffffffU);
    // RTLD_DEFAULT resolves sealed HLE exports across module boundaries.
    CHECK(invoke("dlsym", {0xffffffffU, LibdlFixtureAddress(kLibdlGlCreateShaderOffset), 0U, 0U}) ==
          hle_address("libGLESv2.so", "glCreateShader"));
    CHECK(invoke("dlsym", {0xffffffffU, LibdlFixtureAddress(kLibdlEglGetProcAddressOffset), 0U, 0U}) ==
          hle_address("libEGL.so", "eglGetProcAddress"));
    CHECK(invoke("dlsym", {0xffffffffU, LibdlFixtureAddress(kLibdlMemcpyOffset), 0U, 0U}) ==
          hle_address("libc.so", "memcpy"));
    // Names outside the HLE surface fall back to the guest ELF namespace.
    CHECK(invoke("dlsym", {0xffffffffU, LibdlFixtureAddress(kLibdlPropertyAreaOffset), 0U, 0U}) == 0x10010200U);
    // Unknown names keep failing explicitly.
    CHECK(invoke("dlsym", {0xffffffffU, LibdlFixtureAddress(kLibdlMissingOffset), 0U, 0U}) == 0U);
    // The host GL wrapper library opens the sealed GLES2 boundary.
    const auto hgl = invoke("dlopen", {LibdlFixtureAddress(kLibdlLibhglOffset), 2U, 0U, 0U});
    REQUIRE(hgl != 0U);
    REQUIRE(hgl != 0xffffffffU);
    CHECK(invoke("dlsym", {hgl, LibdlFixtureAddress(kLibdlGlCreateShaderOffset), 0U, 0U}) ==
          hle_address("libGLESv2.so", "glCreateShader"));
    // dlclose treats the pseudo-handle as a no-op and the alias as a normal
    // counted reference.
    CHECK(invoke("dlclose", {0xffffffffU, 0U, 0U, 0U}) == 0U);
    CHECK(invoke("dlclose", {hgl, 0U, 0U, 0U}) == 0U);

    constexpr std::uint32_t kCountAddress = 0x10010280U;
    CHECK(invoke("dl_unwind_find_exidx", {0x10010200U, kCountAddress, 0U, 0U}) == 0x10010900U);
    CHECK(invoke("dl_unwind_find_exidx", {0x50000000U, kCountAddress, 0U, 0U}) == 0U);
    process->Stop();
}

TEST_CASE("libdl boundary handle lookups fall back to the sealed surface") {
    auto libc = LibdlDefaultLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});

    const auto hle_symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols(ogplay::runtime::AndroidApi::api19);
    const auto hle_address = [&](const std::string_view library, const std::string_view symbol) {
        const auto found = std::ranges::find_if(hle_symbols, [&](const ogplay::runtime::BionicHleSymbol& entry) {
            return entry.library == library && entry.symbol == symbol;
        });
        REQUIRE(found != hle_symbols.end());
        return found->address.Value();
    };
    const auto invoke = [&](const std::string_view entry, const std::array<std::uint32_t, 4> registers) {
        return process->Invoke({ogplay::memory::GuestAddress{hle_address("libdl.so", entry)}, registers, {}})
            .return_value;
    };

    // Engines of the KitKat era query GLES2 entry points through the GLES1
    // handle; its own exports keep precedence and misses cross the sealed
    // surface instead of failing.
    const auto gles1 = invoke("dlopen", {LibdlFixtureAddress(kLibdlGles1Offset), 2U, 0U, 0U});
    REQUIRE(gles1 != 0U);
    REQUIRE(gles1 != 0xffffffffU);
    CHECK(invoke("dlsym", {gles1, LibdlFixtureAddress(kLibdlGlVertexPointerOffset), 0U, 0U}) ==
          hle_address("libGLESv1_CM.so", "glVertexPointer"));
    CHECK(invoke("dlsym", {gles1, LibdlFixtureAddress(kLibdlGlCreateShaderOffset), 0U, 0U}) ==
          hle_address("libGLESv2.so", "glCreateShader"));
    CHECK(invoke("dlsym", {gles1, LibdlFixtureAddress(kLibdlMissingOffset), 0U, 0U}) == 0U);
    CHECK(invoke("dlclose", {gles1, 0U, 0U, 0U}) == 0U);
    process->Stop();
}

TEST_CASE("BND-40 guest soinfo lookup calls ELF and boundary exports and retires handles") {
    auto libc = LibdlDefaultLibcElf();
    // Add a real dependency and an intercepted ELF strlen export to the root.
    Put32(libc, 100U, 64U);
    Put32(libc, 104U, 64U);
    Put32(libc, 0x130, 1U);  // DT_NEEDED
    Put32(libc, 0x134, 34U);
    const char extra_strings[] = "libt.so\0strlen";
    for (std::size_t i = 0; i < sizeof(extra_strings); ++i)
        libc[0x182 + i] = static_cast<std::byte>(extra_strings[i]);
    Put32(libc, 0x10c, 49U);
    Put32(libc, 0x11c, 0x10240U);
    Put32(libc, 0x240, 1U);
    Put32(libc, 0x244, 3U);
    Put32(libc, 0x248, 1U);
    Put32(libc, 0x24c, 0U);
    Put32(libc, 0x250, 2U);
    Put32(libc, 0x254, 0U);
    Put32(libc, 0x1d0, 42U);
    Put32(libc, 0x1d4, 0x11020U);
    libc[0x1dc] = std::byte{0x12};
    Put16(libc, 0x1de, 1U);
    const auto put_string = [&](const std::uint32_t offset, const std::string_view name) {
        for (std::size_t i = 0; i < name.size(); ++i)
            libc[0x1000U + offset + i] = static_cast<std::byte>(name[i]);
    };
    constexpr std::uint32_t kRealName = 0x900, kFunctionName = 0x910, kLogName = 0x930;
    constexpr std::uint32_t kLogWrite = 0x940, kLibcName = 0x980, kStrlenName = 0x990, kNoLibrary = 0x9a0;
    put_string(kRealName, "libt.so");
    put_string(kFunctionName, "fixture_add");
    put_string(kLogName, "liblog.so");
    put_string(kLogWrite, "__android_log_write");
    put_string(kLibcName, "libc.so");
    put_string(kStrlenName, "strlen");
    put_string(kNoLibrary, "libmissing.so");
    constexpr std::uint32_t kAbsoluteName = 0x9b0;
    put_string(kAbsoluteName, "_end");
    const std::uint32_t lookup_words[]{
#include "../fixtures/api19_soinfo_lookup.inc"
    };
    for (std::size_t i = 0; i < std::size(lookup_words); ++i)
        Put32(libc, 0x1100U + 4U * i, lookup_words[i]);
    auto real = LibdlDefaultLibcElf();
    const char real_strings[] = "\0libt.so\0fixture_add\0_end";
    std::fill(real.begin() + 0x160, real.begin() + 0x182, std::byte{});
    for (std::size_t i = 0; i < sizeof(real_strings); ++i)
        real[0x160 + i] = static_cast<std::byte>(real_strings[i]);
    Put32(real, 0x1c4, 0x11010U);
    real[0x1cc] = std::byte{0x12};
    Put32(real, 0x194, 3U);
    Put32(real, 0x1a0, 2U);   // Original SysV chain includes the absolute export.
    Put32(real, 0x1d0, 21U);  // _end
    Put32(real, 0x1d4, 0x11040U);
    real[0x1dc] = std::byte{0x10};
    Put16(real, 0x1de, 0xfff1U);       // Original SHN_ABS, within the image.
    Put32(real, 0x1010, 0xe0800001U);  // add r0, r0, r1
    Put32(real, 0x1014, 0xe12fff1eU);  // bx lr
    bool gnu_only{};
    SUBCASE("ordinary SysV ELF references its image tables") {}
    SUBCASE("GNU-only ELF retains synthesized SysV tables") {
        gnu_only = true;
        Put32(real, 0x118, ogplay::loader::kElfDynamicGnuHash);
        Put32(real, 0x11c, 0x10240U);
        Put32(real, 0x240, 1U);  // nbuckets
        Put32(real, 0x244, 1U);  // symoffset
        Put32(real, 0x248, 1U);  // bloom_size
        Put32(real, 0x24c, 5U);  // bloom_shift
        Put32(real, 0x250, UINT32_MAX);
        Put32(real, 0x254, 1U);  // bucket
        Put32(real, 0x258, 0U);
        Put32(real, 0x25c, 1U);  // terminating chain
    }
    const std::array modules{
        ogplay::loader::Elf32ModuleInput{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000}},
        ogplay::loader::Elf32ModuleInput{"libt.so", real, ogplay::memory::GuestAddress{0x20000000}}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process = ogplay::runtime::AndroidGuestProcess::Start({19, modules, {}, 64, 36, 100000, 1, &filesystem, {}});
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols(ogplay::runtime::AndroidApi::api19);
    const auto hle = [&](const std::string_view library, const std::string_view name) {
        const auto found = std::ranges::find_if(
            symbols, [&](const auto& symbol) { return symbol.library == library && symbol.symbol == name; });
        REQUIRE(found != symbols.end());
        return found->address;
    };
    const auto invoke = [&](const ogplay::memory::GuestAddress target, const std::array<std::uint32_t, 4> args) {
        return process->Invoke({target, args, {}}).return_value;
    };
    const auto libdl = [&](const std::string_view name, const std::array<std::uint32_t, 4> args) {
        return invoke(hle("libdl.so", name), args);
    };
    const auto lookup = [&](const std::uint32_t handle, const std::uint32_t name) {
        return invoke(ogplay::memory::GuestAddress{LibdlFixtureAddress(0x100)}, {handle, name, 0, 0});
    };
    const auto access = process->GuestMemoryAccess();
    const auto read32 = [&](const std::uint32_t address) {
        std::array<std::byte, 4> bytes{};
        access.read(ogplay::memory::GuestAddress{address}, bytes);
        return ogplay::base::ReadLittleEndian<std::uint32_t>(std::span{bytes}, 0);
    };
    const auto file = libdl("dlopen", {LibdlFixtureAddress(kRealName), 2, 0, 0});
    std::string open_error;
    if (file == 0) {
        const auto error = libdl("dlerror", {0, 0, 0, 0});
        for (std::uint32_t i = 0; error != 0 && i < 512; ++i) {
            std::array<std::byte, 1> byte{};
            access.read(ogplay::memory::GuestAddress{error}.Add(i), byte);
            if (byte[0] == std::byte{}) break;
            open_error += static_cast<char>(byte[0]);
        }
    }
    INFO(open_error);
    REQUIRE(file >= 0x79000000U);
    CHECK(read32(file + 0x8c) == 0x20010000U);
    CHECK(read32(file + 0x11c) == 0x20000000U);
    if (!gnu_only) {
        CHECK(read32(file + 0xac) == 0x20010160U);
        CHECK(read32(file + 0xb0) == 0x200101b0U);
        CHECK(read32(file + 0xb4) == 1U);  // Original DT_HASH, not bit_ceil(nchain).
        CHECK(read32(file + 0xb8) == 3U);
        CHECK(read32(file + 0xbc) == 0x20010198U);
        CHECK(read32(file + 0xc0) == 0x2001019cU);
        CHECK_THROWS_AS(static_cast<void>(read32(file + 4096U)), ogplay::memory::MemoryFault);
    } else {
        for (const auto offset : {0xacU, 0xb0U, 0xbcU, 0xc0U}) {
            CHECK(read32(file + offset) >= file + ogplay::runtime::detail::kApi19SoinfoSize);
            CHECK(read32(file + offset) < file + 4096U);
        }
        CHECK(read32(file + 0xb4) == 4U);
    }
    CHECK_THROWS_AS(access.write(ogplay::memory::GuestAddress{file}, std::array{std::byte{}}),
                    ogplay::memory::MemoryFault);
    CHECK(read32(file + 0x100) == 1U);
    CHECK(libdl("dlopen", {LibdlFixtureAddress(kRealName), 2, 0, 0}) == file);
    CHECK(read32(file + 0x100) == 2U);
    const auto function = lookup(file, LibdlFixtureAddress(kFunctionName));
    CHECK(function == 0x20011010U);
    CHECK(function == libdl("dlsym", {file, LibdlFixtureAddress(kFunctionName), 0, 0}));
    CHECK(invoke(ogplay::memory::GuestAddress{function}, {20, 22, 0, 0}) == 42U);
    // API19 adds the load bias to SHN_ABS like any other defined symbol, in
    // dlsym, the original table and the synthesized GNU-only table alike.
    CHECK(lookup(file, LibdlFixtureAddress(kAbsoluteName)) == 0x20011040U);
    CHECK(libdl("dlsym", {file, LibdlFixtureAddress(kAbsoluteName), 0, 0}) == 0x20011040U);
    CHECK(lookup(file, LibdlFixtureAddress(kLibdlMissingOffset)) == 0U);
    CHECK(libdl("dlsym", {file, LibdlFixtureAddress(kLibdlMissingOffset), 0, 0}) == 0U);
    CHECK(libdl("dlclose", {file, 0, 0, 0}) == 0U);
    CHECK(read32(file + 0x100) == 1U);
    CHECK(lookup(file, LibdlFixtureAddress(kFunctionName)) == function);
    CHECK(libdl("dlclose", {file, 0, 0, 0}) == 0U);
    CHECK_THROWS_AS(static_cast<void>(read32(file)), ogplay::memory::MemoryFault);
    CHECK(libdl("dlsym", {file, LibdlFixtureAddress(kFunctionName), 0, 0}) == 0U);
    CHECK(libdl("dlclose", {file, 0, 0, 0}) == UINT32_MAX);
    const auto reopened = libdl("dlopen", {LibdlFixtureAddress(kRealName), 2, 0, 0});
    CHECK(reopened != file);
    CHECK(libdl("dlsym", {file, LibdlFixtureAddress(kFunctionName), 0, 0}) == 0U);
    CHECK(libdl("dlclose", {reopened, 0, 0, 0}) == 0U);
    CHECK(libdl("dlopen", {LibdlFixtureAddress(kNoLibrary), 2, 0, 0}) == 0U);

    const auto log = libdl("dlopen", {LibdlFixtureAddress(kLogName), 2, 0, 0});
    REQUIRE(log != 0U);
    CHECK(read32(log + 0x8c) == 0U);
    const auto log_write = lookup(log, LibdlFixtureAddress(kLogWrite));
    CHECK(log_write == hle("liblog.so", "__android_log_write").Value());
    CHECK(log_write == libdl("dlsym", {log, LibdlFixtureAddress(kLogWrite), 0, 0}));
    CHECK_NOTHROW(
        static_cast<void>(invoke(ogplay::memory::GuestAddress{log_write},
                                 {4, LibdlFixtureAddress(kFunctionName), LibdlFixtureAddress(kFunctionName), 0})));
    // Visit every liblog export, exercising non-empty hash collision chains.
    const auto scratch = access.allocate(256);
    for (const auto& symbol : symbols) {
        if (symbol.library != "liblog.so") continue;
        std::vector<std::byte> name;
        for (const char character : symbol.symbol)
            name.push_back(static_cast<std::byte>(character));
        name.push_back(std::byte{});
        access.write(scratch, name);
        CHECK(lookup(log, scratch.Value()) == symbol.address.Value());
    }
    CHECK(libdl("dlclose", {log, 0, 0, 0}) == 0U);
    CHECK_THROWS_AS(static_cast<void>(read32(log)), ogplay::memory::MemoryFault);

    const auto libc_handle = libdl("dlopen", {LibdlFixtureAddress(kLibcName), 2, 0, 0});
    REQUIRE(libc_handle != 0U);
    for (const auto offset : {0xacU, 0xb0U, 0xbcU, 0xc0U}) {
        CHECK(read32(libc_handle + offset) >= libc_handle + ogplay::runtime::detail::kApi19SoinfoSize);
        CHECK(read32(libc_handle + offset) < libc_handle + 4096U);
    }
    const auto intercepted = lookup(libc_handle, LibdlFixtureAddress(kStrlenName));
    CHECK(intercepted == hle("libc.so", "strlen").Value());
    CHECK(intercepted == libdl("dlsym", {libc_handle, LibdlFixtureAddress(kStrlenName), 0, 0}));
    CHECK(invoke(ogplay::memory::GuestAddress{intercepted}, {LibdlFixtureAddress(kFunctionName), 0, 0, 0}) == 11U);
    CHECK(lookup(libc_handle, LibdlFixtureAddress(kLibdlPropertyAreaOffset)) == 0x10010200U);
    CHECK(libdl("dlclose", {libc_handle, 0, 0, 0}) == 0U);
    access.release(scratch, 256);
    process->Stop();
}

TEST_CASE("BND-40 real ELF with more than 65536 exports needs only a soinfo page") {
    constexpr std::uint32_t kExports = 65537U;
    constexpr std::uint32_t kCount = kExports + 1U;
    constexpr std::uint32_t kStrings = 0x300U;
    auto large = MinimalLibcElf();
    large.resize(kStrings, std::byte{});
    const auto append_string = [&](const std::string_view text) {
        const auto offset = static_cast<std::uint32_t>(large.size()) - kStrings;
        for (const char character : text)
            large.push_back(static_cast<std::byte>(character));
        large.push_back(std::byte{});
        return offset;
    };
    append_string("");
    const auto library_name = append_string("liblarge.so");
    std::vector<std::uint32_t> names;
    for (std::uint32_t index = 0; index < kExports; ++index)
        names.push_back(append_string("fixture_export_with_a_long_name_to_exceed_the_synthetic_byte_budget_" +
                                      std::to_string(index)));
    const auto string_size = static_cast<std::uint32_t>(large.size()) - kStrings;
    const auto symtab = (static_cast<std::uint32_t>(large.size()) + 3U) & ~3U;
    const auto hash = symtab + kCount * 16U;
    large.resize(hash + (3U + kCount) * 4U, std::byte{});
    Put32(large, 68, static_cast<std::uint32_t>(large.size()));
    Put32(large, 72, static_cast<std::uint32_t>(large.size()));
    Put32(large, 0x104, 0x10000U + kStrings);
    Put32(large, 0x10c, string_size);
    Put32(large, 0x114, library_name);
    Put32(large, 0x11c, 0x10000U + hash);
    Put32(large, 0x124, 0x10000U + symtab);
    Put32(large, hash, 1U);
    Put32(large, hash + 4U, kCount);
    Put32(large, hash + 8U, 1U);
    for (std::uint32_t index = 1; index < kCount; ++index) {
        Put32(large, symtab + index * 16U, names[index - 1U]);
        Put32(large, symtab + index * 16U + 4U, 0x10000U);
        large[symtab + index * 16U + 12U] = std::byte{0x11};
        Put16(large, symtab + index * 16U + 14U, 1U);
        Put32(large, hash + 12U + index * 4U, index + 1U < kCount ? index + 1U : 0U);
    }
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 100U, 64U);
    Put32(libc, 104U, 64U);
    Put32(libc, 0x130, ogplay::loader::kElfDynamicNeeded);
    Put32(libc, 0x134, 34U);
    Put32(libc, 0x10c, 46U);
    const char dependency[] = "liblarge.so";
    for (std::size_t index = 0; index < sizeof(dependency); ++index)
        libc[0x182U + index] = static_cast<std::byte>(dependency[index]);
    const std::array modules{
        ogplay::loader::Elf32ModuleInput{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000}},
        ogplay::loader::Elf32ModuleInput{"liblarge.so", large, ogplay::memory::GuestAddress{0x20000000}}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process = ogplay::runtime::AndroidGuestProcess::Start({19, modules, {}, 64, 36, 1000, 1, &filesystem, {}});
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols(ogplay::runtime::AndroidApi::api19);
    const auto dlopen = std::ranges::find_if(
        symbols, [](const auto& symbol) { return symbol.library == "libdl.so" && symbol.symbol == "dlopen"; });
    REQUIRE(dlopen != symbols.end());
    const auto handle =
        process->Invoke({dlopen->address, {0x20010000U + kStrings + library_name, 2, 0, 0}, {}}).return_value;
    REQUIRE(handle != 0U);
    const auto access = process->GuestMemoryAccess();
    const auto read32 = [&](const std::uint32_t address) {
        std::array<std::byte, 4> bytes{};
        access.read(ogplay::memory::GuestAddress{address}, bytes);
        return ogplay::base::ReadLittleEndian<std::uint32_t>(std::span{bytes}, 0);
    };
    CHECK(read32(handle + 0xac) == 0x20010000U + kStrings);
    CHECK(read32(handle + 0xb0) == 0x20010000U + symtab);
    CHECK(read32(handle + 0xb4) == 1U);
    CHECK(read32(handle + 0xb8) == kCount);
    CHECK(read32(handle + 0xbc) == 0x20010000U + hash + 8U);
    CHECK(read32(handle + 0xc0) == 0x20010000U + hash + 12U);
    CHECK_THROWS_AS(static_cast<void>(read32(handle + 4096U)), ogplay::memory::MemoryFault);
    process->Stop();
}

TEST_CASE("BND-40 linker metadata rejects invalid projections before mapping") {
    using namespace ogplay::runtime::detail;
    using namespace ogplay::memory;
    AddressSpace memory;
    const GuestRange arena{GuestAddress{0x78000000}, 4096};
    const std::array symbols{Api19LinkerSymbol{"fixture", GuestAddress{0x1234}, 4, 1, 2}};
    const auto before = memory.TrySnapshot()->generation;
    CHECK_THROWS_AS(static_cast<void>(CreateApi19LinkerView(memory, arena, std::string(128, 'a'), GuestAddress{},
                                                            GuestAddress{}, 0, symbols)),
                    ogplay::loader::LinkError);
    auto invalid = symbols;
    invalid[0].name.clear();
    CHECK_THROWS_AS(
        static_cast<void>(CreateApi19LinkerView(memory, arena, "libt.so", GuestAddress{}, GuestAddress{}, 0, invalid)),
        ogplay::loader::LinkError);
    CHECK(memory.TrySnapshot()->generation == before);
    const auto view = CreateApi19LinkerView(memory, arena, "libt.so", GuestAddress{}, GuestAddress{}, 0, symbols);
    CHECK(memory.Read32(view.Handle().Add(0xb4)) == 2U);
    CHECK(memory.Read32(view.Handle().Add(0xb8)) == 2U);
    CHECK_THROWS_AS(memory.Write32(view.Handle(), 0), MemoryFault);
    CHECK_THROWS_AS(
        static_cast<void>(CreateApi19LinkerView(memory, arena, "libt.so", GuestAddress{}, GuestAddress{}, 0, symbols)),
        std::bad_alloc);
    CHECK(memory.Read32(view.Handle().Add(0x100)) == 1U);
}

TEST_CASE("Android guest process owns reusable DexVM native thread contexts") {
    auto libc = LibdlDefaultLibcElf();
    // mmap2(r0-r3), with anonymous fd=-1 and offset=0.
    const std::array code{0xe3e04000U, 0xe3a05000U, 0xe3a070c0U, 0xef000000U, 0xe12fff1eU};
    for (std::size_t i = 0; i < code.size(); ++i)
        Put32(libc, 0x1000 + 4 * i, code[i]);
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});

    const ogplay::memory::GuestAddress mmap_entry{0x10011000U};
    CHECK(process->Invoke({mmap_entry, {0, 0x38000000U, 0, 0x22}, {}}).return_value == 0x7f000000U);
    CHECK(process->Invoke({mmap_entry, {0, 4096, 0, 0x22}, {}}).return_value == 0x69fff000U);

    CHECK_THROWS(process->PrepareDexVmThread(UINT64_C(0x40000004), 0U));
    CHECK_THROWS(process->PrepareDexVmThread(UINT64_C(0x4004), ogplay::runtime::kDexVmThreadMaximum - 1U));
    CHECK_THROWS(process->PrepareDexVmThread(UINT64_C(0x4004), ogplay::runtime::kDexVmThreadMaximum));

    constexpr std::uint64_t first = UINT64_C(0x4000);
    constexpr std::uint64_t second = UINT64_C(0x4001);
    process->PrepareDexVmThread(first, 0);
    CHECK(process->AttachedJniThreadCount() == 2U);
    try {
        process->PrepareDexVmThread(second, 0);
        FAIL("occupied thread slot was accepted");
    } catch (const ogplay::runtime::AndroidGuestProcessError& error) {
        const std::string message{error.what()};
        CHECK(message.find("guest_thread=16385 slot=0 range=[0x6a101000, 0x6a102000)") != std::string::npos);
        CHECK(message.find("guest memory range overlaps an existing mapping") != std::string::npos);
    }
    process->ReleaseDexVmThread(first);
    CHECK(process->AttachedJniThreadCount() == 1U);
    process->PrepareDexVmThread(second, 0);
    CHECK(process->AttachedJniThreadCount() == 2U);
    process->ReleaseDexVmThread(second);
    CHECK(process->AttachedJniThreadCount() == 1U);

    // Worker stacks are mmap-area mappings, so the pool is no longer bound by a fixed
    // 32 MiB stack window; every slot's context coexists and is reusable after release.
    constexpr std::uint32_t kWorkers = 64U;
    for (std::uint32_t slot = 0; slot < kWorkers; ++slot)
        process->PrepareDexVmThread(first + slot, slot);
    CHECK(process->AttachedJniThreadCount() == 1U + kWorkers);
    for (std::uint32_t slot = 0; slot < kWorkers; ++slot)
        process->ReleaseDexVmThread(first + slot);
    CHECK(process->AttachedJniThreadCount() == 1U);
    process->PrepareDexVmThread(first + kWorkers, ogplay::runtime::kDexVmThreadMaximum - 2U);
    process->ReleaseDexVmThread(first + kWorkers);
    for (std::uint32_t slot = 0; slot < 31; ++slot)
        process->PrepareDexVmThread(0x4100U + slot, slot);
    CHECK(process->AttachedJniThreadCount() == 32U);
    for (std::uint32_t slot = 0; slot < 31; ++slot)
        process->ReleaseDexVmThread(0x4100U + slot);
    for (std::uint32_t slot = 0; slot < 31; ++slot) {
        CHECK_NOTHROW(process->PrepareDexVmThread(0x4200U + slot, slot));
        process->ReleaseDexVmThread(0x4200U + slot);
    }
    process->Stop();
}

TEST_CASE("legacy mmap layout covers guest mappings and DexVM worker stacks") {
    auto libc = LibdlDefaultLibcElf();
    // mmap2(r0-r3), with anonymous fd=-1 and offset=0.
    const std::array code{0xe3e04000U, 0xe3a05000U, 0xe3a070c0U, 0xef000000U, 0xe12fff1eU};
    for (std::size_t i = 0; i < code.size(); ++i)
        Put32(libc, 0x1000 + 4 * i, code[i]);
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    ogplay::runtime::AndroidGuestProcessRequest request{19, std::span{&module, 1}, {}, 64, 36, 1000,
                                                        1,  &filesystem,           {}};
    request.mmap_layout = ogplay::runtime::GuestMmapLayout::legacy;
    auto process = ogplay::runtime::AndroidGuestProcess::Start(request);

    const ogplay::memory::GuestAddress mmap_entry{0x10011000U};
    CHECK(process->Invoke({mmap_entry, {0, 4096, 0, 0x22}, {}}).return_value == 0x40000000U);
    process->PrepareDexVmThread(UINT64_C(0x4000), 0);
    CHECK(process->Invoke({mmap_entry, {0, 4096, 0, 0x22}, {}}).return_value ==
          0x40001000U + ogplay::runtime::kDexVmStackSize);
    process->ReleaseDexVmThread(UINT64_C(0x4000));
    process->Stop();
}

TEST_CASE("pending signals run on the owner of an idle or nested guest thread") {
    using namespace ogplay;
    constexpr std::uint32_t kCode = 0x10011000U;
    constexpr std::uint32_t kMarker = 0x10010300U;
    constexpr std::uint32_t kAction = 0x10010320U;
    auto libc = LibdlDefaultLibcElf();
    const auto code = [&](const std::uint32_t offset, const std::initializer_list<std::uint32_t> words) {
        std::uint32_t index = 0x1000U + offset;
        for (const auto word : words) {
            Put32(libc, index, word);
            index += 4U;
        }
    };
    code(0x00, {0xe3a07043U, 0xef000000U, 0xe12fff1eU});  // sigaction
    code(0x10, {0xe3a070eeU, 0xef000000U, 0xe12fff1eU});  // tkill
    // handler: record signal and stack pointer.
    code(0x20, {0xe59f1008U, 0xe5810000U, 0xe581d004U, 0xe12fff1eU, kMarker});
    // Nested: live callee-saved values across a host call.
    const auto hle_symbols = runtime::detail::BuildAndroidBoundarySymbols(runtime::AndroidApi::api19);
    const auto dlopen = std::ranges::find_if(
        hle_symbols, [](const auto& entry) { return entry.library == "libdl.so" && entry.symbol == "dlopen"; });
    REQUIRE(dlopen != hle_symbols.end());
    code(0x40,  // push {r4-r11,lr}; mov r4,#0x55; mov r11,#0xaa; ldr r3,[pc,#4]; blx r3; pop {r4-r11,pc}
         {0xe92d4ff0U, 0xe3a04055U, 0xe3a0b0aaU, 0xe59f3004U, 0xe12fff33U, 0xe8bd8ff0U, dlopen->address.Value()});
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto process =
        runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 100000, 1, &filesystem, {}});
    const auto guest = process->GuestMemoryAccess();
    const auto read = [&](const std::uint32_t address) {
        std::array<std::byte, 4> bytes{};
        guest.read(memory::GuestAddress{address}, bytes);
        std::uint32_t value{};
        for (std::size_t i = 0; i < bytes.size(); ++i)
            value |= std::to_integer<std::uint32_t>(bytes[i]) << (8U * i);
        return value;
    };
    const auto write = [&](const std::uint32_t address, const std::uint32_t value) {
        std::array<std::byte, 4> bytes{};
        for (std::size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = static_cast<std::byte>(value >> (8U * i));
        guest.write(memory::GuestAddress{address}, bytes);
    };
    const auto call = [&](const std::uint32_t offset, const std::uint32_t r0, const std::uint32_t r1) {
        return process->Invoke({memory::GuestAddress{kCode + offset}, {r0, r1, 0, 0}, {}}).return_value;
    };

    constexpr std::uint32_t kThread = 0x4000;
    process->PrepareDexVmThread(kThread, 0);
    write(kAction, kCode + 0x20);
    for (const auto offset : {4U, 8U, 12U})
        write(kAction + offset, 0);
    REQUIRE(call(0x00, 30, kAction) == 0);
    int sent = 0;
    process->SetSignalObserver([&] { ++sent; });
    CHECK_FALSE(process->AnySignalPending());

    // Nothing executes on the target, so only its owner can run the handler.
    REQUIRE(call(0x10, kThread, 30) == 0);
    CHECK(sent == 1);
    CHECK(process->AnySignalPending());
    CHECK(process->SignalDeliverable(kThread));
    CHECK_FALSE(process->SignalDeliverable(1));
    CHECK(read(kMarker) == 0);
    std::thread([&] { process->DeliverSignals(kThread, 7); }).join();
    CHECK(read(kMarker) == 30);
    CHECK_FALSE(process->AnySignalPending());
    CHECK_FALSE(process->SignalDeliverable(kThread));
    write(kMarker, 0);
    process->DeliverSignals(kThread, 7);  // nothing pending
    CHECK(read(kMarker) == 0);

    // The root waits in the host below a guest frame; the handler runs under
    // that frame and sees its callee-saved registers on the guest stack.
    int nested = 0;
    process->SetNativeLibraryLoadHandler([&](std::string_view, std::uint64_t) -> runtime::AndroidGuestApplicationLoad {
        ++nested;
        REQUIRE(call(0x10, 1, 30) == 0);
        // The nested tkill call delivers to itself before returning.
        CHECK(read(kMarker) == 30);
        write(kMarker, 0);
        std::thread([&] {
            runtime::A32GuestCallFrame sender;
            sender.target = memory::GuestAddress{kCode + 0x10};
            sender.registers = {1, 30, 0, 0};
            sender.thread_id = kThread;
            CHECK(process->Invoke(sender).return_value == 0);
        }).join();
        CHECK(process->SignalDeliverable(1));
        process->DeliverSignals(1, 1);
        CHECK(read(kMarker) == 30);
        const auto spilled = read(kMarker + 4) + 752U;
        CHECK(read(spilled) == 0x55U);
        CHECK(read(spilled + 28U) == 0xaaU);
        throw loader::LinkError("no such library");
    });
    const std::string_view name = "libnested.so";
    for (std::size_t i = 0; i <= name.size(); ++i) {
        const std::array byte{i < name.size() ? static_cast<std::byte>(name[i]) : std::byte{}};
        guest.write(memory::GuestAddress{kAction + 0x20U + static_cast<std::uint32_t>(i)}, byte);
    }
    CHECK(call(0x40, kAction + 0x20, 2) == 0);
    CHECK(nested == 1);

    // Teardown never starts another handler.
    std::thread([&] {
        runtime::A32GuestCallFrame sender;
        sender.target = memory::GuestAddress{kCode + 0x10};
        sender.registers = {1, 30, 0, 0};
        sender.thread_id = kThread;
        CHECK(process->Invoke(sender).return_value == 0);
    }).join();
    CHECK(process->SignalDeliverable(1));
    process->BeginTeardown();
    CHECK_FALSE(process->SignalDeliverable(1));
    process->SetSignalObserver({});
    process->ReleaseDexVmThread(kThread);
    process->Stop();
}

TEST_CASE("legacy Android guest call session delegates process ownership") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    ogplay::runtime::AndroidGuestCallSessionRequest request{19,   "libc.so", std::span{&module, 1}, {}, 64, 36,
                                                            1000, 1,         &filesystem,           {}};
    request.proc_facts = {8192U, 4096U};
    request.proc_facts.cpu = {4, 1500};
    auto session = ogplay::runtime::AndroidGuestCallSession::Start(request);
    CHECK(session->Running());
    CHECK(session->GuestJavaVm().Value() != 0);
    const auto meminfo = ReadVfsText(filesystem, "/proc/meminfo");
    CHECK(ProcMemoryValue(meminfo, "MemTotal:") == 8192U);
    CHECK(ProcMemoryValue(meminfo, "MemFree:") == 4096U);
    CHECK(session->CpuConfig().cores == 4U);
    CHECK(ReadVfsText(filesystem, "/sys/devices/system/cpu/online") == "0-3\n");
    session->Stop();
    CHECK_FALSE(session->Running());
}

TEST_CASE("Android guest process teardown interrupts blocked AudioTrack write") {
    auto libc = MinimalLibcElf();
    const ogplay::loader::Elf32ModuleInput module{"libc.so", libc, ogplay::memory::GuestAddress{0x10000000U}};
    ogplay::runtime::VirtualFileSystem filesystem;
    auto process =
        ogplay::runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}});
    auto& mixer = process->PcmPlayback();
    const auto player = mixer.CreatePlayer({48000U, 1U, 16U}, 255U);
    const std::array pcm{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
    REQUIRE(mixer.EnqueueBlocking(player, pcm, pcm.size()) == ogplay::audio::OpenSlesEnqueueResult::enqueued);

    std::atomic result{ogplay::audio::OpenSlesEnqueueResult::enqueued};
    std::jthread writer([&] { result = mixer.EnqueueBlocking(player, pcm, pcm.size()); });
    bool parked{};
    for (std::size_t attempt = 0; attempt < 100000U; ++attempt) {
        if (mixer.BlockingWriterCount() == 1U) {
            parked = true;
            break;
        }
        std::this_thread::yield();
    }
    process->BeginTeardown();
    writer.join();
    REQUIRE(parked);
    CHECK(result.load() == ogplay::audio::OpenSlesEnqueueResult::interrupted);
    process->Stop();
}

// Runnable RX code and a deliberately failing fini prove that cancellation
// and process exit are not treated as a successful DSO unload.
TEST_CASE("DVM-234 graceful cleanup retains native execution until retirement") {
    using namespace ogplay;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x1000, 0xe3a07014U);  // getpid; svc; bx lr
    Put32(libc, 0x1004, 0xef000000U);
    Put32(libc, 0x1008, 0xe12fff1eU);
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto process =
        runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 100, 1, &filesystem, {}});
    const runtime::A32GuestCallFrame frame{memory::GuestAddress{0x10011000U}, {}, {}, 1, true};
    CHECK(process->Invoke(frame).return_value != 0U);
    process->RunGracefulCleanup([&] {
        CHECK(process->CleanupDeadlineNs() != 0);
        CHECK(process->Invoke(frame).return_value != 0U);
    });
    const auto deadline = process->CleanupDeadlineNs();
    CHECK(process->Invoke(frame).return_value != 0U);
    CHECK_NOTHROW(process->PrepareDexVmThread(16385, 0));
    process->BeginTeardown();
    CHECK_THROWS_WITH(process->PrepareDexVmThread(16386, 1), "new guest thread rejected during teardown");
    CHECK_THROWS_AS(static_cast<void>(process->Invoke(frame)), runtime::A32GuestCallCancelled);
    CHECK_THROWS_WITH(process->RunGracefulCleanup([] {}), "teardown cleanup admission rejected");
    process->RunTeardownCleanup([&] {
        CHECK(process->CleanupDeadlineNs() == deadline);
        CHECK(process->Invoke(frame).return_value != 0U);
    });
    CHECK_NOTHROW(process->Stop());
    CHECK_FALSE(process->Running());
}

TEST_CASE("DVM-218 teardown cleanup is owner scoped and cumulatively bounded") {
    using namespace ogplay;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x130, loader::kElfDynamicFini);
    Put32(libc, 0x134, 0x11040U);
    Put32(libc, 0x138, 0U);
    Put32(libc, 100, 64U);
    Put32(libc, 104, 64U);
    Put32(libc, 0x1000, 0xe3a07014U);  // getpid; svc; bx lr
    Put32(libc, 0x1004, 0xef000000U);
    Put32(libc, 0x1008, 0xe12fff1eU);
    Put32(libc, 0x1040, 0xe5900000U);  // fini reads null if attempted
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto process = runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 40, 1, &filesystem, {}});
    const runtime::A32GuestCallFrame frame{memory::GuestAddress{0x10011000U}, {}, {}, 1, true};
    CHECK_THROWS_WITH(process->RunTeardownCleanup([] {}), "teardown cleanup admission rejected");
    process->BeginTeardown();
    CHECK_THROWS_AS(static_cast<void>(process->Invoke(frame)), runtime::A32GuestCallCancelled);
    std::atomic<bool> rejected{};
    std::jthread other([&] {
        try {
            process->RunTeardownCleanup([] {});
        } catch (const runtime::AndroidGuestProcessError&) {
            rejected = true;
        }
    });
    other.join();
    CHECK(rejected.load());
    CHECK_THROWS_WITH(process->PrepareDexVmThread(16385, 0), "new guest thread rejected during teardown");
    std::size_t returned{};
    CHECK_THROWS(process->RunTeardownCleanup([&] {
        // Nested scopes cannot reset the process cleanup budget.
        for (std::size_t index = 0; index < 100; ++index) {
            process->RunTeardownCleanup([&] {
                const auto result = process->Invoke(frame);
                CHECK(result.return_value != 0U);
                ++returned;
            });
        }
    }));
    CHECK(returned > 0U);
    CHECK(returned < 40U);
    // Failed cleanup does not enter the faulty fini; host resources still close.
    CHECK_NOTHROW(process->Stop());
    CHECK_FALSE(process->Running());
    CHECK(process->AttachedJniThreadCount() == 0U);
    CHECK_NOTHROW(process->Stop());
    CHECK_THROWS_WITH(process->RunTeardownCleanup([] {}), "teardown cleanup admission rejected");
}

TEST_CASE("DVM-232 DSO fini has a shared wall deadline and rejects oversized sleeps") {
    using namespace ogplay;
    for (const bool long_sleep : {false, true}) {
        auto libc = LibdlDefaultLibcElf();
        Put32(libc, 0x130, loader::kElfDynamicFini);
        Put32(libc, 0x134, 0x11040U);
        Put32(libc, 0x138, 0U);
        Put32(libc, 100, 64U);
        Put32(libc, 104, 64U);
        Put32(libc, 0x1040, 0xe92d4080U);  // push r7,lr
        Put32(libc, 0x1044, 0xe24dd008U);  // reserve timespec
        Put32(libc, 0x1048, long_sleep ? 0xe3a0201eU : 0xe3a02000U);
        Put32(libc, 0x104c, 0xe58d2000U);  // seconds
        Put32(libc, 0x1050, 0xe59f2018U);  // nanoseconds literal
        Put32(libc, 0x1054, 0xe58d2004U);
        Put32(libc, 0x1058, 0xe1a0000dU);  // request = sp
        Put32(libc, 0x105c, 0xe3a070a2U);  // nanosleep
        Put32(libc, 0x1060, 0xef000000U);
        Put32(libc, 0x1064, 0xeafffffbU);  // repeat
        Put32(libc, 0x1070, long_sleep ? 0U : 10000000U);
        const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
        runtime::VirtualFileSystem filesystem;
        auto process =
            runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 10000000, 1, &filesystem, {}});
        const auto start = hal::Clock::SteadyTimestampNs();
        std::string failure;
        try {
            process->Stop();
        } catch (const std::exception& error) {
            failure = error.what();
        }
        REQUIRE(failure.find("teardown cleanup wall-time budget exhausted") != std::string::npos);
        const auto elapsed = hal::Clock::SteadyTimestampNs() - start;
        CHECK(elapsed < UINT64_C(4000000000));
        if (!long_sleep) CHECK(elapsed > UINT64_C(1000000000));
        CHECK_FALSE(process->Running());
        CHECK(process->AttachedJniThreadCount() == 0);
        CHECK_NOTHROW(process->Stop());
    }
}

TEST_CASE("DVM-232/DVM-236 healthy DSO fini honors termination policy and runs at most once") {
    using namespace ogplay;
    auto policy = runtime::GuestFinalizationPolicy::permitted;
    std::uint32_t expected = 1;
    SUBCASE("healthy host shutdown permits fini") {}
    SUBCASE("terminated guest forbids another fini") {
        policy = runtime::GuestFinalizationPolicy::forbidden;
        expected = 0;
    }
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x130, loader::kElfDynamicFini);
    Put32(libc, 0x134, 0x11040U);
    Put32(libc, 0x138, 0U);
    Put32(libc, 100, 64U);
    Put32(libc, 104, 64U);
    Put32(libc, 0x1040, 0xe59f0010U);  // load marker address
    Put32(libc, 0x1044, 0xe5901000U);
    Put32(libc, 0x1048, 0xe2811001U);
    Put32(libc, 0x104c, 0xe5801000U);  // increment once
    Put32(libc, 0x1050, 0xe12fff1eU);
    Put32(libc, 0x1058, 0x10010300U);
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto process =
        runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 100000, 1, &filesystem, {}});
    const auto read_marker = [&] {
        std::array<std::byte, 4> bytes{};
        process->GuestMemoryAccess().read(memory::GuestAddress{0x10010300U}, bytes);
        return base::ReadLittleEndian<std::uint32_t>(std::span{bytes}, 0);
    };
    CHECK(read_marker() == 0);
    CHECK_NOTHROW(process->Stop(policy));
    CHECK(read_marker() == expected);
    CHECK(process->AttachedJniThreadCount() == 0);
    CHECK_NOTHROW(process->Stop());
    CHECK(read_marker() == expected);
}

TEST_CASE("DVM-232 fatal native CPU faults quarantine guest calls and skip fini") {
    using namespace ogplay;
    base::Logger logger;
    base::Logger* selected_logger = &logger;
    SUBCASE("structured logger") {}
    SUBCASE("null logger") {
        selected_logger = nullptr;
    }
    SUBCASE("throwing logger sink") {
        class ThrowingSink final : public base::LogSink {
            void Consume(const base::LogRecord&, std::string_view, std::string_view) override {
                throw std::runtime_error("log sink failed");
            }
        };

        logger.AddSink(std::make_shared<ThrowingSink>(), base::LogLevel::error, "runtime.native_fault");
    }
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x130, loader::kElfDynamicFini);
    Put32(libc, 0x134, 0x11040U);
    Put32(libc, 0x138, 0U);
    Put32(libc, 100, 64U);
    Put32(libc, 104, 64U);
    Put32(libc, 0x1000, 0xe5901000U);  // native entry reads null
    Put32(libc, 0x1040, 0xe5902000U);  // fini also faults if attempted
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    runtime::AndroidGuestProcessRequest request{19, std::span{&module, 1}, {}, 64, 36, 100000, 1, &filesystem, {}};
    request.boundary_options.logger = selected_logger;
    auto process = runtime::AndroidGuestProcess::Start(request);
    std::string failure;
    try {
        static_cast<void>(process->Invoke({memory::GuestAddress{0x10011000U}}));
    } catch (const std::exception& error) {
        failure = error.what();
    }
    CHECK(failure.find("reason=memory_fault(4)") != std::string::npos);
    std::string rejected;
    try {
        static_cast<void>(process->Invoke({memory::GuestAddress{0x10011040U}}));
        FAIL("faulted process admitted another guest call");
    } catch (const runtime::AndroidGuestProcessError& error) {
        rejected = error.what();
    }
    CHECK(rejected.starts_with("guest native state is unsafe after a CPU fault\n"));
    CHECK(rejected.find("reason=memory_fault(4)") != std::string::npos);
    CHECK(rejected.find("guest_thread=1") != std::string::npos);
    CHECK(rejected.find("registers:") != std::string::npos);
    CHECK(rejected.find("backtrace:") != std::string::npos);
    CHECK(rejected.find("code:") != std::string::npos);
    // A different host thread and a different target must see the same record.
    std::string second_rejected;
    std::thread reader([&] {
        try {
            static_cast<void>(process->Invoke({memory::GuestAddress{0x10011000U}}));
        } catch (const runtime::AndroidGuestProcessError& error) {
            second_rejected = error.what();
        }
    });
    reader.join();
    CHECK(second_rejected == rejected);
    const auto logs = logger.Snapshot(base::LogLevel::error, "runtime.native_fault");
    if (selected_logger) {
        REQUIRE(logs.size() == 1);
        CHECK(logs.front().level == base::LogLevel::error);
        CHECK(logs.front().guest_thread == 1);
        REQUIRE(logs.front().fields.size() == 1);
        const auto& record = std::get<std::string>(logs.front().fields.front().value);
        constexpr std::string_view cause_header = "\n  cause:\n";
        const auto cause = record.find(cause_header);
        REQUIRE(cause != std::string::npos);
        // The record nests every line of the original text below its label.
        std::istringstream lines(record.substr(cause + cause_header.size()));
        std::string original;
        for (std::string line; std::getline(lines, line);) {
            REQUIRE(line.starts_with("    "));
            if (!original.empty()) original += '\n';
            original += line.substr(4);
        }
        CHECK(failure.ends_with(original));
    } else {
        CHECK(logs.empty());
    }
    process->BeginTeardown();
    CHECK_THROWS_WITH(process->RunTeardownCleanup([] {}), "guest cleanup unavailable after a CPU fault");
    CHECK_NOTHROW(process->Stop());
    CHECK_FALSE(process->Running());
    CHECK(process->AttachedJniThreadCount() == 0);
    CHECK_NOTHROW(process->Stop());
}

TEST_CASE("native fault record retains Java identity across nested faults and rejected calls") {
    using namespace ogplay;
    using namespace runtime;
    base::Logger logger;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x1000, 0xe3a07014U);  // outer getpid reaches the observer
    Put32(libc, 0x1004, 0xef000000U);
    Put32(libc, 0x1008, 0xe12fff1eU);
    Put32(libc, 0x1040, 0xe5901000U);  // inner native reads null
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    VirtualFileSystem filesystem;
    AndroidGuestProcessRequest request{19, std::span{&module, 1}, {}, 64, 36, 100000, 1, &filesystem, {}};
    request.boundary_options.logger = &logger;
    std::unique_ptr<AndroidGuestProcess> process;
    JniObjectIdentity java_class{};
    bool wrap_rejection = false;
    bool registered = false;
    SUBCASE("outer host-call fault") {}
    SUBCASE("rejected call wrapped in another fault") {
        wrap_rejection = true;
    }
    SUBCASE("RegisterNatives target") {
        registered = true;
    }
    request.guest_call_slice_observer = [&](std::uint64_t) {
        A32GuestCallFrame inner{memory::GuestAddress{0x10011040U}};
        inner.thread_id = 16388;
        // Owned strings go out of scope before another thread reads the record.
        const std::string native_class = "com/unity3d/player/UnityPlayer";
        const std::string native_method = "nativeRender";
        const std::string native_descriptor = "()Z";
        inner.native_class = native_class;
        inner.native_method = native_method;
        inner.native_descriptor = native_descriptor;
        try {
            if (registered) {
                NativeMethodBinding binding(native_class, native_method, native_descriptor);
                static_cast<void>(process->TryInvokeNative(binding, java_class, inner));
            } else
                static_cast<void>(process->Invoke(inner));
        } catch (const AndroidGuestProcessError&) {
            if (wrap_rejection) {
                try {
                    static_cast<void>(process->Invoke(inner));
                } catch (const AndroidGuestProcessError& error) {
                    throw A32GuestHostCallError("secondary rejected call: " + std::string(error.what()));
                }
            }
            throw A32GuestHostCallError("secondary outer host-call fault");
        }
    };
    process = AndroidGuestProcess::Start(request);
    java_class = process->Classes().RegisterClass({"com/unity3d/player/UnityPlayer", {}, {}, {}});
    const JniNativeMethod native{"nativeRender", "()Z", memory::GuestAddress{0x10011040U}};
    process->Natives().RegisterNatives(java_class, std::span{&native, 1});
    process->PrepareDexVmThread(16388, 0);
    A32GuestCallFrame outer{memory::GuestAddress{0x10011000U}};
    outer.thread_id = 16388;
    outer.native_method = "outerNative";
    CHECK_THROWS_AS(static_cast<void>(process->Invoke(outer)), A32GuestHostCallError);
    std::string rejected;
    std::thread reader([&] {
        try {
            static_cast<void>(process->Invoke({memory::GuestAddress{0x10011000U}}));
        } catch (const AndroidGuestProcessError& error) {
            rejected = error.what();
        }
    });
    reader.join();
    CHECK(rejected.find("guest_thread=16388") != std::string::npos);
    CHECK(rejected.find("class=com/unity3d/player/UnityPlayer") != std::string::npos);
    CHECK(rejected.find("method=nativeRender") != std::string::npos);
    CHECK(rejected.find("descriptor=()Z") != std::string::npos);
    CHECK(rejected.find("address=0x00000000") != std::string::npos);
    CHECK(rejected.find("secondary") == std::string::npos);
    CHECK(rejected.find("outerNative") == std::string::npos);
    const auto logs = logger.Snapshot(base::LogLevel::error, "runtime.native_fault");
    REQUIRE(logs.size() == 1);
    CHECK(logs.front().guest_thread == 16388);
    CHECK_NOTHROW(process->Stop());
}

TEST_CASE("native fault diagnostic text is bounded and explicitly truncated") {
    using namespace ogplay;
    using namespace runtime;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x1000, 0xe3a07014U);  // getpid reaches the observer
    Put32(libc, 0x1004, 0xef000000U);
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    VirtualFileSystem filesystem;
    base::Logger logger;
    AndroidGuestProcessRequest request{19, std::span{&module, 1}, {}, 64, 36, 100000, 1, &filesystem, {}};
    request.boundary_options.logger = &logger;
    request.guest_call_slice_observer = [](std::uint64_t) {
        throw A32GuestCallFault("original fault: " + std::string(16384, 'x'));
    };
    auto process = AndroidGuestProcess::Start(request);
    CHECK_THROWS_AS(static_cast<void>(process->Invoke({memory::GuestAddress{0x10011000U}})), AndroidGuestProcessError);
    const auto logs = logger.Snapshot(base::LogLevel::error, "runtime.native_fault");
    REQUIRE(logs.size() == 1);
    const auto& record = std::get<std::string>(logs.front().fields.front().value);
    CHECK(record.size() == 8192);
    CHECK(record.find("original fault:") != std::string::npos);
    CHECK(record.ends_with("\n[truncated]"));
    try {
        static_cast<void>(process->Invoke({memory::GuestAddress{0x10011000U}}));
        FAIL("faulted process admitted another guest call");
    } catch (const AndroidGuestProcessError& error) {
        const std::string_view rejected{error.what()};
        CHECK(rejected.find("original fault:") != std::string_view::npos);
        CHECK(rejected.ends_with("\n  [truncated]"));
    }
    CHECK_NOTHROW(process->Stop());
}

TEST_CASE("DVM-218 native process exit skips a second fini and keeps its code") {
    using namespace ogplay;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x130, loader::kElfDynamicFini);
    Put32(libc, 0x134, 0x11040U);
    Put32(libc, 0x138, 0U);
    Put32(libc, 100, 64U);
    Put32(libc, 104, 64U);
    Put32(libc, 0x1000, 0xe3a00017U);  // exit_group(23)
    Put32(libc, 0x1004, 0xe3a070f8U);
    Put32(libc, 0x1008, 0xef000000U);
    Put32(libc, 0x1040, 0xe5900000U);  // fini would read null
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto session = runtime::AndroidGuestCallSession::Start(
        {19, "libc.so", std::span{&module, 1}, {}, 64, 36, 100, 1, &filesystem, {}});
    session->BeginTeardown();
    try {
        session->RunTeardownCleanup([&] {
            static_cast<void>(session->Invoke({memory::GuestAddress{0x10011000U}, {}, {}, 1, true}));
            FAIL("exit_group returned to its caller");
        });
        FAIL("exit_group did not unwind");
    } catch (const runtime::A32GuestCallExit& exit) {
        CHECK(exit.State().exit_code == 23);
        CHECK(exit.State().exit_request.origin == runtime::GuestThreadExitOrigin::syscall_exit_group);
    }
    CHECK(session->NativeExitCode() == 23);
    CHECK_NOTHROW(session->Stop());
    CHECK_FALSE(session->Running());
    CHECK_FALSE(session->Environment().IsThreadAttached(1));
    CHECK_NOTHROW(session->Stop());
}

TEST_CASE("APS-14 native termination signal query preserves native exit admission") {
    using namespace ogplay;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x1000, 0xe3a00001U);  // tkill(root tid=1, SIGABRT=6)
    Put32(libc, 0x1004, 0xe3a01006U);
    Put32(libc, 0x1008, 0xe3a070eeU);
    Put32(libc, 0x100c, 0xef000000U);
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto session = runtime::AndroidGuestCallSession::Start(
        {19, "libc.so", std::span{&module, 1}, {}, 64, 36, 100, 1, &filesystem, {}});
    CHECK_FALSE(session->Process().NativeTerminationSignal().has_value());
    CHECK_THROWS_AS(static_cast<void>(session->Invoke({memory::GuestAddress{0x10011000U}})),
                    runtime::AndroidGuestCallSessionError);
    CHECK(session->Process().NativeTerminationSignal() == 6);
    CHECK_FALSE(session->NativeExitCode().has_value());
    CHECK_NOTHROW(session->Stop());
}

TEST_CASE("DVM-218 native worker quiescence preserves root cleanup and closes clone admission") {
    using namespace ogplay;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x130, loader::kElfDynamicFini);
    Put32(libc, 0x134, 0x11040U);
    Put32(libc, 0x138, 0U);
    Put32(libc, 100, 64U);
    Put32(libc, 104, 64U);
    const std::array code{0xe3a07078U, 0xef000000U, 0xe3500000U, 0x1a000003U, 0xe3a07014U,
                          0xef000000U, 0xeafffffcU, 0xe1a00000U, 0xe12fff1eU};
    for (std::size_t index = 0; index < code.size(); ++index)
        Put32(libc, 0x1000U + index * 4U, code[index]);
    Put32(libc, 0x1040, 0xe5900000U);
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto process =
        runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 100, 1, &filesystem, {}});
    const auto flags = runtime::kLinuxCloneVm | runtime::kLinuxCloneFs | runtime::kLinuxCloneFiles |
                       runtime::kLinuxCloneSighand | runtime::kLinuxCloneThread | runtime::kLinuxCloneSysvsem;
    const runtime::A32GuestCallFrame frame{
        memory::GuestAddress{0x10011000U}, {flags, 0x10010ff0U, 0U, 0U}, {}, 1, true};
    CHECK(process->Invoke(frame).return_value == 2U);
    CHECK_NOTHROW(process->QuiesceNativeWorkers());
    CHECK(process->Running());
    CHECK(process->Environment().IsThreadAttached(1));
    CHECK_NOTHROW(process->QuiesceNativeWorkers());
    process->RunTeardownCleanup([&] { CHECK(static_cast<std::int32_t>(process->Invoke(frame).return_value) == -11); });
    CHECK_THROWS(process->Stop());  // quiescence did not prematurely execute fini
    CHECK_FALSE(process->Running());
    CHECK(process->AttachedJniThreadCount() == 0U);
    CHECK_NOTHROW(process->Stop());
}

TEST_CASE("DVM-218 failed fini is reported after host detach and is not retried") {
    using namespace ogplay;
    auto libc = LibdlDefaultLibcElf();
    Put32(libc, 0x130, loader::kElfDynamicFini);
    Put32(libc, 0x134, 0x11040U);
    Put32(libc, 0x138, 0U);
    Put32(libc, 100, 64U);
    Put32(libc, 104, 64U);
    Put32(libc, 0x1040, 0xe5900000U);
    const loader::Elf32ModuleInput module{"libc.so", libc, memory::GuestAddress{0x10000000U}};
    runtime::VirtualFileSystem filesystem;
    auto process =
        runtime::AndroidGuestProcess::Start({19, std::span{&module, 1}, {}, 64, 36, 100, 1, &filesystem, {}});
    CHECK_THROWS(process->Stop());
    CHECK_FALSE(process->Running());
    CHECK(process->AttachedJniThreadCount() == 0U);
    CHECK_NOTHROW(process->Stop());
}

TEST_CASE("Android guest call session validates its complete launch request") {
    ogplay::runtime::VirtualFileSystem filesystem;
    const std::array<std::byte, 4> bytes{};
    const ogplay::loader::Elf32ModuleInput module{"root.so", bytes, ogplay::memory::GuestAddress{0x10000000U}};

    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestCallSession::Start(
                             {19, "", std::span{&module, 1}, {}, 64, 36, 1000, 1, &filesystem, {}})),
                         "Android guest call session request is incomplete",
                         ogplay::runtime::AndroidGuestCallSessionError);
    CHECK_THROWS_WITH_AS(static_cast<void>(ogplay::runtime::AndroidGuestCallSession::Start(
                             {19, "root.so", std::span{&module, 1}, {}, 64, 36, 1000, 1, nullptr, {}})),
                         "Android guest call session request is incomplete",
                         ogplay::runtime::AndroidGuestCallSessionError);
}

TEST_CASE("Android guest platform handlers publish facts state and explicit failures") {
    using namespace ogplay::runtime;
    JniClassRegistry classes;
    const auto device = classes.RegisterClass({"fixture/Device",
                                               {},
                                               {{"a", "()[B", "device.identifier_bytes", true},
                                                {"d", "()[B", "application.version_bytes", true},
                                                {"IsWifiEnable", "()Z", "network.wifi_enabled", true},
                                                {"e", "(I)V", "device.set_unique_code", true}},
                                               {}});
    const auto game = classes.RegisterClass({"fixture/Game",
                                             {},
                                             {{"sendAppToBackground", "()V", "activity.send_to_background", true},
                                              {"setFullyLoaded", "()V", "activity.set_fully_loaded", true},
                                              {"IsInternetAvaliable", "()I", "network.internet_available", true},
                                              {"showIAPDialog", "(I)V", "platform.unavailable", true}},
                                             {}});
    const auto renderer = classes.RegisterClass({"fixture/Renderer",
                                                 {},
                                                 {{"getKeyboardText", "()[B", "keyboard.text_bytes", true},
                                                  {"setKeyboard", "(ILjava/lang/String;I)V", "keyboard.set", true},
                                                  {"isKeyboardVisible", "()I", "keyboard.visible", true},
                                                  {"swapEGLBuffers", "()V", "display.swap_managed_surface", true}},
                                                 {}});
    JniInvocationEngine invocations{classes};
    JniEnvironment environment;
    environment.AttachThread(7U);
    ogplay::runtime::HostCopyJavaPayloadProvider strings_payload;
    TestJniStrings strings{strings_payload};
    ogplay::runtime::HostCopyJavaPayloadProvider arrays_payload;
    JniPrimitiveArrayStore arrays{arrays_payload};
    AndroidGuestPlatformState state;
    BindAndroidGuestJavaPlatformHandlers(invocations, environment, strings, arrays, state,
                                         {.installation_id = "fixture-id", .version_name = "1.2.3"});

    const auto invoke = [&](const JniObjectIdentity java_class, const char* name, const char* signature,
                            const std::span<const JniValue> arguments = {}) {
        const auto method = classes.GetMethodId(java_class, name, signature, true);
        REQUIRE(method.has_value());
        return invocations.InvokeStatic(7U, java_class, *method, arguments, JniArgumentSource::value_array);
    };
    const auto identifier = std::get<JniReference>(invoke(device, "a", "()[B"));
    const auto identifier_object = environment.ResolveObjectForHle(7U, identifier);
    REQUIRE(identifier_object.has_value());
    CHECK(std::get<std::vector<JniByte>>(arrays.Region(*identifier_object, 0, arrays.Length(*identifier_object))) ==
          std::vector<JniByte>{'f', 'i', 'x', 't', 'u', 'r', 'e', '-', 'i', 'd'});
    CHECK(std::get<JniBoolean>(invoke(device, "IsWifiEnable", "()Z")) == 0U);
    const std::array<JniValue, 1> unique{JniInt{53412}};
    static_cast<void>(invoke(device, "e", "(I)V", unique));
    REQUIRE(state.UniqueCode().has_value());
    CHECK(*state.UniqueCode() == 53412);
    CHECK(std::get<JniInt>(invoke(game, "IsInternetAvaliable", "()I")) == 0);
    static_cast<void>(invoke(game, "sendAppToBackground", "()V"));
    static_cast<void>(invoke(game, "setFullyLoaded", "()V"));
    CHECK(state.BackgroundRequested());
    CHECK(state.FullyLoaded());

    const std::array<std::uint8_t, 4> keyboard_utf8{'t', 'e', 's', 't'};
    const auto keyboard_object = strings.CreateModifiedUtf8(keyboard_utf8);
    const auto keyboard = environment.PublishLocalObject(7U, keyboard_object);
    const std::array<JniValue, 3> set_keyboard{JniInt{1}, keyboard, JniInt{32}};
    static_cast<void>(invoke(renderer, "setKeyboard", "(ILjava/lang/String;I)V", set_keyboard));
    CHECK(std::get<JniInt>(invoke(renderer, "isKeyboardVisible", "()I")) == 1);
    CHECK(state.KeyboardText() == std::vector<JniChar>{'t', 'e', 's', 't'});
    static_cast<void>(invoke(renderer, "swapEGLBuffers", "()V"));
    CHECK(state.ManagedSwapRequests() == 1U);

    const std::array<JniValue, 1> dialog{JniInt{1}};
    CHECK_THROWS_WITH_AS(static_cast<void>(invoke(game, "showIAPDialog", "(I)V", dialog)),
                         "Android guest platform callback is unavailable: showIAPDialog(I)V",
                         AndroidGuestCallSessionError);
    environment.DetachThread(7U);
}

TEST_CASE("Android guest Java display handler records screen sleep policy") {
    ogplay::runtime::JniClassRegistry classes;
    const auto java_class = classes.RegisterClass(
        {"fixture/JavaDisplay", {}, {{"changeDisplayMode", "(I)V", "display.change_mode", true}}, {}});
    const auto method = classes.GetMethodId(java_class, "changeDisplayMode", "(I)V", true);
    REQUIRE(method.has_value());
    ogplay::runtime::JniInvocationEngine invocations{classes};
    ogplay::runtime::FrameworkScreenPolicyState screen_policy;
    ogplay::runtime::BindAndroidGuestJavaDisplayHandlers(invocations, screen_policy);

    const std::array<ogplay::runtime::JniValue, 1> allow_sleep{ogplay::runtime::JniInt{1}};
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *method, allow_sleep, ogplay::runtime::JniArgumentSource::variadic));
    REQUIRE(screen_policy.SleepAllowed().has_value());
    CHECK(*screen_policy.SleepAllowed());

    const std::array<ogplay::runtime::JniValue, 1> keep_awake{ogplay::runtime::JniInt{0}};
    static_cast<void>(
        invocations.InvokeStatic(2U, java_class, *method, keep_awake, ogplay::runtime::JniArgumentSource::value_array));
    REQUIRE(screen_policy.SleepAllowed().has_value());
    CHECK_FALSE(*screen_policy.SleepAllowed());
    CHECK(screen_policy.RequestCount() == 2U);
}

TEST_CASE("Android guest Java process exit requests session shutdown") {
    ogplay::runtime::JniClassRegistry classes;
    const auto java_class =
        classes.RegisterClass({"fixture/JavaProcess", {}, {{"Exit", "()V", "process.exit", true}}, {}});
    const auto method = classes.GetMethodId(java_class, "Exit", "()V", true);
    REQUIRE(method.has_value());
    ogplay::runtime::JniInvocationEngine invocations{classes};
    ogplay::runtime::AndroidGuestProcessState process_state;
    ogplay::runtime::BindAndroidGuestJavaProcessHandlers(invocations, process_state);

    CHECK_FALSE(process_state.ExitRequested());
    CHECK(process_state.ExitRequestCount() == 0U);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *method, {}, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(process_state.ExitRequested());
    CHECK(process_state.ExitRequestCount() == 1U);
}

TEST_CASE("Android guest Java locale handler returns legacy language index") {
    ogplay::runtime::JniClassRegistry classes;
    const auto java_class = classes.RegisterClass(
        {"fixture/JavaLocale", {}, {{"detectPhoneLang", "()I", "locale.detect_phone_language", true}}, {}});
    const auto method = classes.GetMethodId(java_class, "detectPhoneLang", "()I", true);
    REQUIRE(method.has_value());
    ogplay::runtime::JniInvocationEngine invocations{classes};
    ogplay::runtime::BindAndroidGuestJavaLocaleHandlers(invocations, {"fra", "FR"});

    const auto result =
        invocations.InvokeStatic(1U, java_class, *method, {}, ogplay::runtime::JniArgumentSource::value_array);
    CHECK(std::get<ogplay::runtime::JniInt>(result) == 0);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"de", "DE"}) == 1);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"ita", "IT"}) == 2);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"es", "ES"}) == 3);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"jpn", "JP"}) == 4);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"eng", "US"}) == 5);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"pt", "BR"}) == 6);
    CHECK(ogplay::runtime::LegacyPhoneLanguageIndex({"zh", "CN"}) == 5);
    CHECK_THROWS_AS(static_cast<void>(ogplay::runtime::LegacyPhoneLanguageIndex({"EN", "US"})),
                    ogplay::runtime::FrameworkLocaleError);
}

TEST_CASE("Android guest Java movie handler publishes the exact request") {
    ogplay::runtime::JniClassRegistry classes;
    const auto java_class = classes.RegisterClass(
        {"fixture/JavaMovie", {}, {{"loadMovie", "(Ljava/lang/String;)V", "audio.load_movie", true}}, {}});
    const auto method = classes.GetMethodId(java_class, "loadMovie", "(Ljava/lang/String;)V", true);
    REQUIRE(method.has_value());

    ogplay::runtime::JniEnvironment environment;
    environment.AttachThread(7U);
    ogplay::runtime::HostCopyJavaPayloadProvider strings_payload;
    ogplay::runtime::TestJniStrings strings{strings_payload};
    const std::array<ogplay::runtime::JniChar, 9> name{'i', 'n', 't', 'r', 'o', '.', 'm', 'p', '4'};
    const auto identity = strings.Create(name);
    const auto reference = environment.PublishLocalObject(7U, identity);
    ogplay::runtime::JniInvocationEngine invocations{classes};
    ogplay::runtime::AndroidGuestMovieState movie_state;
    ogplay::runtime::BindAndroidGuestJavaMovieHandlers(invocations, environment, strings, movie_state);

    const std::array<ogplay::runtime::JniValue, 1> arguments{reference};
    static_cast<void>(
        invocations.InvokeStatic(7U, java_class, *method, arguments, ogplay::runtime::JniArgumentSource::variadic));
    const auto latest = movie_state.Latest();
    REQUIRE(latest.has_value());
    CHECK(latest->sequence == 1U);
    CHECK(latest->thread_id == 7U);
    CHECK(latest->name == std::vector<ogplay::runtime::JniChar>{name.begin(), name.end()});
    CHECK(movie_state.RequestCount() == 1U);

    const std::array<ogplay::runtime::JniValue, 1> null_arguments{ogplay::runtime::JniReference{}};
    CHECK_THROWS_WITH_AS(static_cast<void>(invocations.InvokeStatic(7U, java_class, *method, null_arguments,
                                                                    ogplay::runtime::JniArgumentSource::value_array)),
                         "Android guest movie name cannot be null", ogplay::runtime::AndroidGuestCallSessionError);
    CHECK(movie_state.RequestCount() == 1U);

    const auto non_string = environment.PublishLocalObject(7U, ogplay::runtime::AllocateJniHostObjectIdentity());
    const std::array<ogplay::runtime::JniValue, 1> non_string_arguments{non_string};
    CHECK_THROWS_WITH_AS(static_cast<void>(invocations.InvokeStatic(7U, java_class, *method, non_string_arguments,
                                                                    ogplay::runtime::JniArgumentSource::value_array)),
                         "JNI object is not a String", ogplay::runtime::JniStringError);
    CHECK(movie_state.RequestCount() == 1U);

    const std::vector<ogplay::runtime::JniChar> oversized(4097U, 'x');
    CHECK_THROWS_WITH_AS(movie_state.Request(7U, oversized), "Android guest movie request is invalid",
                         ogplay::runtime::AndroidGuestCallSessionError);
    CHECK(movie_state.RequestCount() == 1U);
}

TEST_CASE("Android guest Java audio handlers own SoundPool lifecycle") {
    ogplay::runtime::JniClassRegistry classes;
    const auto java_class =
        classes.RegisterClass({"fixture/JavaAudio",
                               {},
                               {{"destroySoundPool", "()V", "audio.destroy_sound_pool", true},
                                {"initSoundPoolArray", "()V", "audio.init_sound_pool_array", true},
                                {"stopAllSounds", "()V", "audio.stop_all_sounds", true},
                                {"stopAllPool", "(I)V", "audio.stop_all_pool", true},
                                {"stopAllBig", "(I)V", "audio.stop_all_big", true},
                                {"isSoundLoaded", "(II)I", "audio.is_sound_loaded", true},
                                {"isSoundLoadedBig", "(I)I", "audio.is_sound_loaded_big", true},
                                {"unloadSound", "(II)V", "audio.unload_sound", true},
                                {"unloadSoundBig", "(I)V", "audio.unload_sound_big", true},
                                {"playSound", "(IIF)V", "audio.play_sound", true},
                                {"playSoundBig", "(IF)V", "audio.play_sound_big", true},
                                {"playSoundBigLooping", "(IFZ)V", "audio.play_sound_big_looping", true},
                                {"loadSound", "(II)V", "audio.load_sound", true},
                                {"loadSoundBig", "(I)V", "audio.load_sound_big", true},
                                {"pauseSound", "(II)V", "audio.pause_sound", true},
                                {"pauseSoundBig", "(I)V", "audio.pause_sound_big", true},
                                {"pauseAllSoundBig", "()V", "audio.pause_all_big", true},
                                {"resumeSound", "(II)V", "audio.resume_sound", true},
                                {"resumeSoundBig", "(I)V", "audio.resume_sound_big", true},
                                {"resumeAllSoundBig", "()V", "audio.resume_all_big", true},
                                {"stopSound", "(II)V", "audio.stop_sound", true},
                                {"stopSoundBig", "(I)V", "audio.stop_sound_big", true},
                                {"setVolume", "(IIF)V", "audio.set_volume", true},
                                {"setVolumeBig", "(IF)V", "audio.set_volume_big", true},
                                {"setPitch", "(IIF)V", "audio.set_pitch", true},
                                {"resetSound", "(I)V", "audio.reset_sound", true}},
                               {}});
    const auto method = classes.GetMethodId(java_class, "destroySoundPool", "()V", true);
    REQUIRE(method.has_value());
    const auto initialize = classes.GetMethodId(java_class, "initSoundPoolArray", "()V", true);
    REQUIRE(initialize.has_value());
    const auto stop_all = classes.GetMethodId(java_class, "stopAllSounds", "()V", true);
    const auto stop_pool = classes.GetMethodId(java_class, "stopAllPool", "(I)V", true);
    const auto stop_big = classes.GetMethodId(java_class, "stopAllBig", "(I)V", true);
    const auto is_loaded = classes.GetMethodId(java_class, "isSoundLoaded", "(II)I", true);
    const auto is_loaded_big = classes.GetMethodId(java_class, "isSoundLoadedBig", "(I)I", true);
    const auto unload = classes.GetMethodId(java_class, "unloadSound", "(II)V", true);
    const auto unload_big = classes.GetMethodId(java_class, "unloadSoundBig", "(I)V", true);
    const auto play = classes.GetMethodId(java_class, "playSound", "(IIF)V", true);
    const auto play_big = classes.GetMethodId(java_class, "playSoundBig", "(IF)V", true);
    const auto play_big_looping = classes.GetMethodId(java_class, "playSoundBigLooping", "(IFZ)V", true);
    const auto load = classes.GetMethodId(java_class, "loadSound", "(II)V", true);
    const auto load_big = classes.GetMethodId(java_class, "loadSoundBig", "(I)V", true);
    const auto pause = classes.GetMethodId(java_class, "pauseSound", "(II)V", true);
    const auto pause_big = classes.GetMethodId(java_class, "pauseSoundBig", "(I)V", true);
    const auto pause_all_big = classes.GetMethodId(java_class, "pauseAllSoundBig", "()V", true);
    const auto resume = classes.GetMethodId(java_class, "resumeSound", "(II)V", true);
    const auto resume_big = classes.GetMethodId(java_class, "resumeSoundBig", "(I)V", true);
    const auto resume_all_big = classes.GetMethodId(java_class, "resumeAllSoundBig", "()V", true);
    const auto stop = classes.GetMethodId(java_class, "stopSound", "(II)V", true);
    const auto stop_big_voice = classes.GetMethodId(java_class, "stopSoundBig", "(I)V", true);
    const auto set_volume = classes.GetMethodId(java_class, "setVolume", "(IIF)V", true);
    const auto set_volume_big = classes.GetMethodId(java_class, "setVolumeBig", "(IF)V", true);
    const auto set_pitch = classes.GetMethodId(java_class, "setPitch", "(IIF)V", true);
    const auto reset = classes.GetMethodId(java_class, "resetSound", "(I)V", true);
    REQUIRE(stop_all.has_value());
    REQUIRE(stop_pool.has_value());
    REQUIRE(stop_big.has_value());
    REQUIRE(is_loaded.has_value());
    REQUIRE(is_loaded_big.has_value());
    REQUIRE(unload.has_value());
    REQUIRE(unload_big.has_value());
    REQUIRE(play.has_value());
    REQUIRE(play_big.has_value());
    REQUIRE(play_big_looping.has_value());
    REQUIRE(load.has_value());
    REQUIRE(load_big.has_value());
    REQUIRE(pause.has_value());
    REQUIRE(pause_big.has_value());
    REQUIRE(pause_all_big.has_value());
    REQUIRE(resume.has_value());
    REQUIRE(resume_big.has_value());
    REQUIRE(resume_all_big.has_value());
    REQUIRE(stop.has_value());
    REQUIRE(stop_big_voice.has_value());
    REQUIRE(set_volume.has_value());
    REQUIRE(set_volume_big.has_value());
    REQUIRE(set_pitch.has_value());
    REQUIRE(reset.has_value());
    ogplay::runtime::JniInvocationEngine invocations{classes};
    CHECK_THROWS_WITH_AS(static_cast<void>(invocations.InvokeStatic(1U, java_class, *method, {},
                                                                    ogplay::runtime::JniArgumentSource::variadic)),
                         "JNI method implementation has no registered handler: "
                         "audio.destroy_sound_pool",
                         ogplay::runtime::JniInvocationError);

    ogplay::audio::JavaSoundPoolState sound_pool;
    ogplay::runtime::BindAndroidGuestJavaAudioHandlers(invocations, sound_pool);
    CHECK(sound_pool.Active());
    CHECK(std::holds_alternative<std::monostate>(
        invocations.InvokeStatic(1U, java_class, *method, {}, ogplay::runtime::JniArgumentSource::variadic)));
    CHECK_FALSE(sound_pool.Active());
    CHECK(sound_pool.DestructionCount() == 1U);
    CHECK_FALSE(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::pool, 2));
    CHECK(sound_pool.LoadedResourceCount() == 0U);

    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *method, {}, ogplay::runtime::JniArgumentSource::va_list));
    CHECK(sound_pool.DestructionCount() == 1U);

    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *initialize, {}, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.Active());
    CHECK(sound_pool.InitializationCount() == 1U);

    const std::array<ogplay::runtime::JniValue, 2> pool_resource{ogplay::runtime::JniInt{2},
                                                                 ogplay::runtime::JniInt{7}};
    const std::array<ogplay::runtime::JniValue, 1> big_resource{ogplay::runtime::JniInt{7}};
    const std::array<ogplay::runtime::JniValue, 3> pool_play{ogplay::runtime::JniInt{2}, ogplay::runtime::JniInt{7},
                                                             ogplay::runtime::JniFloat{0.5F}};
    const std::array<ogplay::runtime::JniValue, 2> big_play{ogplay::runtime::JniInt{7},
                                                            ogplay::runtime::JniFloat{0.75F}};
    const std::array<ogplay::runtime::JniValue, 3> big_looping_play{
        ogplay::runtime::JniInt{7}, ogplay::runtime::JniFloat{0.75F}, ogplay::runtime::JniBoolean{1U}};
    CHECK(std::get<ogplay::runtime::JniInt>(invocations.InvokeStatic(
              1U, java_class, *is_loaded, pool_resource, ogplay::runtime::JniArgumentSource::value_array)) == -1);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *play, pool_play, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.ActiveVoiceCount() == 0U);
    CHECK(sound_pool.PendingLoadCount() == 1U);
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *load, pool_resource,
                                               ogplay::runtime::JniArgumentSource::value_array));
    CHECK(sound_pool.PendingLoadCount() == 1U);
    CHECK(sound_pool.RequestLoad(ogplay::audio::JavaSoundPoolKind::pool, 99));
    CHECK(sound_pool.PendingLoadCount() == 2U);
    CHECK(sound_pool.Unload(ogplay::audio::JavaSoundPoolKind::pool, 99));
    CHECK(sound_pool.PendingLoadCount() == 1U);
    CHECK(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::pool, 2));
    CHECK(sound_pool.PendingLoadCount() == 0U);
    CHECK(std::get<ogplay::runtime::JniInt>(invocations.InvokeStatic(
              1U, java_class, *is_loaded, pool_resource, ogplay::runtime::JniArgumentSource::variadic)) == 0);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *play, pool_play, ogplay::runtime::JniArgumentSource::va_list));
    CHECK(sound_pool.ActiveVoiceCount() == 1U);
    CHECK(std::get<ogplay::runtime::JniInt>(invocations.InvokeStatic(
              1U, java_class, *is_loaded_big, big_resource, ogplay::runtime::JniArgumentSource::va_list)) == -1);
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *load_big, big_resource,
                                               ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.PendingLoadCount() == 1U);
    CHECK(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::big, 7));
    CHECK(sound_pool.PendingLoadCount() == 0U);
    CHECK(std::get<ogplay::runtime::JniInt>(invocations.InvokeStatic(
              1U, java_class, *is_loaded_big, big_resource, ogplay::runtime::JniArgumentSource::value_array)) == 0);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *play_big, big_play, ogplay::runtime::JniArgumentSource::value_array));
    CHECK_FALSE(sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0)->looping);
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *play_big_looping, big_looping_play,
                                               ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0)->looping);
    CHECK(sound_pool.ActiveVoiceCount() == 2U);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *pause, pool_resource, ogplay::runtime::JniArgumentSource::variadic));
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *pause_big, big_resource,
                                               ogplay::runtime::JniArgumentSource::va_list));
    const auto paused_pool = sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::pool, 2, 7);
    const auto paused_big = sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0);
    REQUIRE(paused_pool.has_value());
    REQUIRE(paused_big.has_value());
    CHECK(paused_pool->status == ogplay::audio::JavaSoundPoolVoiceStatus::paused);
    CHECK(paused_big->status == ogplay::audio::JavaSoundPoolVoiceStatus::paused);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *resume_all_big, {}, ogplay::runtime::JniArgumentSource::value_array));
    CHECK(sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::pool, 2, 7)->status ==
          ogplay::audio::JavaSoundPoolVoiceStatus::paused);
    CHECK(sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0)->status ==
          ogplay::audio::JavaSoundPoolVoiceStatus::playing);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *pause_all_big, {}, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0)->status ==
          ogplay::audio::JavaSoundPoolVoiceStatus::paused);
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *resume, pool_resource,
                                               ogplay::runtime::JniArgumentSource::value_array));
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *resume_big, big_resource,
                                               ogplay::runtime::JniArgumentSource::variadic));
    const std::array<ogplay::runtime::JniValue, 3> pool_properties{
        ogplay::runtime::JniInt{2}, ogplay::runtime::JniInt{7}, ogplay::runtime::JniFloat{1.5F}};
    const std::array<ogplay::runtime::JniValue, 2> big_volume{ogplay::runtime::JniInt{7},
                                                              ogplay::runtime::JniFloat{0.5F}};
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *set_volume, pool_play, ogplay::runtime::JniArgumentSource::va_list));
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *set_volume_big, big_volume,
                                               ogplay::runtime::JniArgumentSource::value_array));
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *set_pitch, pool_properties,
                                               ogplay::runtime::JniArgumentSource::variadic));
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *reset, big_resource, ogplay::runtime::JniArgumentSource::va_list));
    const auto pool_snapshot = sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::pool, 2, 7);
    const auto big_snapshot = sound_pool.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0);
    REQUIRE(pool_snapshot.has_value());
    REQUIRE(big_snapshot.has_value());
    CHECK(pool_snapshot->status == ogplay::audio::JavaSoundPoolVoiceStatus::playing);
    CHECK(pool_snapshot->volume == 0.5F);
    CHECK(pool_snapshot->pitch == 1.5F);
    CHECK(big_snapshot->status == ogplay::audio::JavaSoundPoolVoiceStatus::playing);
    CHECK(big_snapshot->volume == 0.5F);
    CHECK(big_snapshot->reset_count == 1U);
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *stop, pool_resource,
                                               ogplay::runtime::JniArgumentSource::value_array));
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *stop_big_voice, big_resource,
                                               ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.ActiveVoiceCount() == 0U);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *play_big, big_play, ogplay::runtime::JniArgumentSource::value_array));
    CHECK(sound_pool.ActiveVoiceCount() == 1U);
    CHECK(sound_pool.LoadedResourceCount() == 2U);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *unload, pool_resource, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(std::get<ogplay::runtime::JniInt>(invocations.InvokeStatic(
              1U, java_class, *is_loaded, pool_resource, ogplay::runtime::JniArgumentSource::va_list)) == -1);
    CHECK(sound_pool.ActiveVoiceCount() == 1U);
    CHECK(sound_pool.LoadedResourceCount() == 1U);
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *unload_big, big_resource,
                                               ogplay::runtime::JniArgumentSource::value_array));
    CHECK(sound_pool.LoadedResourceCount() == 0U);
    CHECK(sound_pool.ActiveVoiceCount() == 0U);
    CHECK(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::big, 7));
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *initialize, {}, ogplay::runtime::JniArgumentSource::value_array));
    CHECK(sound_pool.InitializationCount() == 1U);

    CHECK(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::pool, 7));
    CHECK(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::pool, 8));
    CHECK(sound_pool.MarkLoaded(ogplay::audio::JavaSoundPoolKind::big, 9));
    CHECK(sound_pool.Play(ogplay::audio::JavaSoundPoolKind::pool, 7, 1, 1.0F));
    CHECK(sound_pool.Play(ogplay::audio::JavaSoundPoolKind::pool, 8, 2, 0.5F));
    CHECK(sound_pool.Play(ogplay::audio::JavaSoundPoolKind::big, 9, 0, 0.25F));
    CHECK(sound_pool.Play(ogplay::audio::JavaSoundPoolKind::pool, 7, 1, 0.25F));
    CHECK_FALSE(sound_pool.Play(ogplay::audio::JavaSoundPoolKind::pool, 7, 3, 1.25F));
    CHECK(sound_pool.ActiveVoiceCount() == 3U);
    const std::array<ogplay::runtime::JniValue, 1> keep_seven{ogplay::runtime::JniInt{7}};
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *stop_pool, keep_seven, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(sound_pool.ActiveVoiceCount() == 2U);

    const std::array<ogplay::runtime::JniValue, 1> stop_every_big{ogplay::runtime::JniInt{-1}};
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *stop_big, stop_every_big,
                                               ogplay::runtime::JniArgumentSource::va_list));
    CHECK(sound_pool.ActiveVoiceCount() == 1U);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *stop_all, {}, ogplay::runtime::JniArgumentSource::value_array));
    CHECK(sound_pool.ActiveVoiceCount() == 0U);
    CHECK(sound_pool.LoadedResourceCount() == 4U);
    sound_pool.Destroy();
    CHECK(sound_pool.LoadedResourceCount() == 0U);
    CHECK(sound_pool.PendingLoadCount() == 0U);
    CHECK(std::get<ogplay::runtime::JniInt>(invocations.InvokeStatic(
              1U, java_class, *is_loaded_big, big_resource, ogplay::runtime::JniArgumentSource::variadic)) == -1);
}

TEST_CASE("Android guest SoundPool handlers commit decoded mixer voices") {
    ogplay::runtime::JniClassRegistry classes;
    const auto java_class =
        classes.RegisterClass({"fixture/DecodedAudio",
                               {},
                               {{"loadSound", "(II)V", "audio.load_sound", true},
                                {"loadSoundBig", "(I)V", "audio.load_sound_big", true},
                                {"playSound", "(IIF)V", "audio.play_sound", true},
                                {"playSoundBig", "(IF)V", "audio.play_sound_big", true},
                                {"playSoundBigLooping", "(IFZ)V", "audio.play_sound_big_looping", true},
                                {"pauseSound", "(II)V", "audio.pause_sound", true},
                                {"pauseAllSoundBig", "()V", "audio.pause_all_big", true},
                                {"resumeSound", "(II)V", "audio.resume_sound", true},
                                {"resumeAllSoundBig", "()V", "audio.resume_all_big", true},
                                {"stopSound", "(II)V", "audio.stop_sound", true},
                                {"unloadSound", "(II)V", "audio.unload_sound", true}},
                               {}});
    const auto load = classes.GetMethodId(java_class, "loadSound", "(II)V", true);
    const auto play = classes.GetMethodId(java_class, "playSound", "(IIF)V", true);
    const auto load_big = classes.GetMethodId(java_class, "loadSoundBig", "(I)V", true);
    const auto play_big_looping = classes.GetMethodId(java_class, "playSoundBigLooping", "(IFZ)V", true);
    const auto pause_all_big = classes.GetMethodId(java_class, "pauseAllSoundBig", "()V", true);
    const auto resume_all_big = classes.GetMethodId(java_class, "resumeAllSoundBig", "()V", true);
    const auto pause = classes.GetMethodId(java_class, "pauseSound", "(II)V", true);
    const auto resume = classes.GetMethodId(java_class, "resumeSound", "(II)V", true);
    const auto stop = classes.GetMethodId(java_class, "stopSound", "(II)V", true);
    const auto unload = classes.GetMethodId(java_class, "unloadSound", "(II)V", true);
    REQUIRE(load.has_value());
    REQUIRE(play.has_value());
    REQUIRE(load_big.has_value());
    REQUIRE(play_big_looping.has_value());
    REQUIRE(pause_all_big.has_value());
    REQUIRE(resume_all_big.has_value());
    REQUIRE(pause.has_value());
    REQUIRE(resume.has_value());
    REQUIRE(stop.has_value());
    REQUIRE(unload.has_value());

    const auto encoded = ReadAudioFixture();
    ogplay::audio::JavaSoundPoolMixer mixer{[&encoded](const ogplay::audio::EncodedAudioSource& source) {
        return source.resource == 7 ? encoded : std::vector<std::byte>{};
    }};
    ogplay::audio::JavaSoundPoolState state;
    ogplay::runtime::JniInvocationEngine invocations{classes};
    ogplay::runtime::BindAndroidGuestJavaAudioHandlers(invocations, state, &mixer);
    const std::array<ogplay::runtime::JniValue, 2> voice{ogplay::runtime::JniInt{7}, ogplay::runtime::JniInt{2}};
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *load, voice, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(state.IsLoaded(ogplay::audio::JavaSoundPoolKind::pool, 7));
    CHECK(mixer.LoadedResourceCount() == 1U);

    const std::array<ogplay::runtime::JniValue, 3> play_voice{ogplay::runtime::JniInt{7}, ogplay::runtime::JniInt{2},
                                                              ogplay::runtime::JniFloat{0.5F}};
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *play, play_voice, ogplay::runtime::JniArgumentSource::value_array));
    CHECK(state.ActiveVoiceCount() == 1U);
    CHECK(mixer.ActiveVoiceCount() == 1U);
    std::vector<std::int16_t> output(1024U * 2U);
    CHECK(mixer.RenderStereoPcm16(output, 48000U) == 1024U);
    CHECK(std::ranges::any_of(output, [](const auto sample) { return sample != 0; }));

    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *pause, voice, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(mixer.RenderStereoPcm16(output, 48000U) == 1024U);
    CHECK(std::ranges::all_of(output, [](const auto sample) { return sample == 0; }));
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *resume, voice, ogplay::runtime::JniArgumentSource::variadic));
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *stop, voice, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(state.ActiveVoiceCount() == 0U);
    CHECK(mixer.ActiveVoiceCount() == 0U);
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *unload, voice, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(state.LoadedResourceCount() == 0U);
    CHECK(mixer.LoadedResourceCount() == 0U);

    const std::array<ogplay::runtime::JniValue, 1> big_resource{ogplay::runtime::JniInt{7}};
    const std::array<ogplay::runtime::JniValue, 3> big_looping_play{
        ogplay::runtime::JniInt{7}, ogplay::runtime::JniFloat{0.5F}, ogplay::runtime::JniBoolean{1U}};
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *load_big, big_resource,
                                               ogplay::runtime::JniArgumentSource::variadic));
    static_cast<void>(invocations.InvokeStatic(1U, java_class, *play_big_looping, big_looping_play,
                                               ogplay::runtime::JniArgumentSource::value_array));
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *pause_all_big, {}, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(mixer.RenderStereoPcm16(output, 48000U) == 1024U);
    CHECK(std::ranges::all_of(output, [](const auto sample) { return sample == 0; }));
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *resume_all_big, {}, ogplay::runtime::JniArgumentSource::value_array));
    CHECK(mixer.RenderStereoPcm16(output, 48000U) == 1024U);
    CHECK(std::ranges::any_of(output, [](const auto sample) { return sample != 0; }));
    for (std::size_t chunk = 0; chunk < 256U; ++chunk) {
        static_cast<void>(mixer.RenderStereoPcm16(output, 48000U));
    }
    CHECK(mixer.ActiveVoiceCount() == 1U);
    CHECK(state.Snapshot(ogplay::audio::JavaSoundPoolKind::big, 7, 0)->looping);

    const std::array<ogplay::runtime::JniValue, 2> missing{ogplay::runtime::JniInt{99}, ogplay::runtime::JniInt{0}};
    static_cast<void>(
        invocations.InvokeStatic(1U, java_class, *load, missing, ogplay::runtime::JniArgumentSource::variadic));
    CHECK(state.PendingLoadCount() == 1U);
    REQUIRE(mixer.LoadFailure(99).has_value());
}

TEST_CASE("OpenSL callback queue overflow counts drops and rate limits warnings") {
    using namespace ogplay;
    runtime::OpenSlesCallbackQueue queue;
    base::Logger logger;
    runtime::OpenSlesGuestCallback callback;
    callback.function = 1U;
    callback.argument_count = 1U;
    for (std::size_t index = 0; index < 256U; ++index)
        REQUIRE(queue.Push(callback, &logger));
    for (std::size_t index = 0; index < 9U; ++index)
        CHECK_FALSE(queue.Push(callback, &logger));
    CHECK(queue.Dropped() == 9U);
    const auto logs = logger.TrySnapshot(128U);
    REQUIRE(logs);
    REQUIRE(logs->size() == 4U);  // drops 1, 2, 4 and 8
    for (const auto& log : *logs) {
        CHECK(log.level == base::LogLevel::warn);
        CHECK(log.category == "runtime.opensles.callback_overflow");
    }
    queue.pop_front();
    CHECK(queue.Push(callback, &logger));
    CHECK(queue.Dropped() == 9U);
}
