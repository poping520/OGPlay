#include <doctest/doctest.h>
#include "ogplay/runtime/integration/dexvm_android.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include "ogplay/hal/clock.h"
#include <future>
#include "ogplay/runtime/vfs/vfs.h"
#include <unordered_map>
#include <utility>
#include <vector>

#include "ogplay/cpu/interpreter.h"
#include "ogplay/cpu/dynarmic.h"
#include "ogplay/base/logger.h"
#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/gles_transfer_state.h"
#include "ogplay/memory/bus.h"
#include "ogplay/loader/link_namespace.h"
#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "ogplay/runtime/execution/guest_thread_runner.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/modules/gles1/gles1_dispatch.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/modules/gles1/gles1_query.h"
#include "runtime/boundary/modules/gles1/gles1_support.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/services/graphics_dispatch.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"

#include "android_boundary_fixture.h"

using namespace ogplay::test::android_boundary;

TEST_CASE("Android boundary progress table is conservative by family") {
    using ogplay::runtime::SupervisorCallProgress;
    CHECK(ogplay::runtime::detail::ClassifyAndroidBoundaryProgress("libEGL.so", "eglSwapBuffers", 1U) ==
          SupervisorCallProgress::handled_advanced);
    CHECK(ogplay::runtime::detail::ClassifyAndroidBoundaryProgress("libEGL.so", "eglSwapBuffers", 0U) ==
          SupervisorCallProgress::handled_idle);
    CHECK(ogplay::runtime::detail::ClassifyAndroidBoundaryProgress("libOpenSLES.so", "$BufferQueue.Enqueue", 0U) ==
          SupervisorCallProgress::handled_advanced);
    CHECK(ogplay::runtime::detail::ClassifyAndroidBoundaryProgress("libOpenSLES.so", "$BufferQueue.GetState", 0U) ==
          SupervisorCallProgress::handled_idle);
    CHECK(ogplay::runtime::detail::ClassifyAndroidBoundaryProgress("libGLESv2.so", "glDrawArrays", 0U) ==
          SupervisorCallProgress::handled_idle);
}

TEST_CASE("Android boundary maps explicit Thumb HLE thunks") {
    BoundaryFixture fixture;
    const auto address = fixture.boundary.Symbols().Lookup("libEGL.so", "eglGetDisplay");
    REQUIRE(address.has_value());
    CHECK(fixture.bus.Fetch16(ogplay::memory::GuestAddress{address->Value() & ~1U}) == 0xdf02U);
    auto state = fixture.cpu.GetState();
    state.SetState(ogplay::cpu::ExecutionState::thumb);
    state.SetRegister(ogplay::cpu::CoreRegister::pc, address->Value() & ~1U);
    fixture.cpu.SetState(state);
    const auto executed = fixture.cpu.Run(4);
    INFO("executed HLE pc=" << executed.pc.Value());
    REQUIRE(executed.reason == ogplay::cpu::RunStopReason::supervisor_call);
    REQUIRE(fixture.boundary.Handle(fixture.cpu, executed));
    CHECK(fixture.CallProgress("libEGL.so", "eglGetDisplay") == ogplay::runtime::SupervisorCallProgress::handled_idle);
    CHECK(fixture.cpu.GetState().Register(ogplay::cpu::CoreRegister::r0) == 1);
    const ogplay::cpu::RunResult unknown{
        1,           ogplay::cpu::RunStopReason::supervisor_call, ogplay::memory::GuestAddress{0x60000f00U}, 0xdf02U, 2,
        std::nullopt};
    CHECK_FALSE(fixture.boundary.Handle(fixture.cpu, unknown));
}

TEST_CASE("Android boundary fast host call continues inside Dynarmic run") {
    BoundaryFixture fixture;
    const ogplay::memory::GuestAddress return_trap{0x6e102000U};
    fixture.memory.Map({return_trap, fixture.memory.PageSize()},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    fixture.bus.Write16(return_trap, 0xdf01U);
    fixture.memory.Protect({return_trap, fixture.memory.PageSize()},
                           ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::execute);
    const auto address = fixture.boundary.Symbols().Lookup("libEGL.so", "eglGetDisplay");
    REQUIRE(address.has_value());

    ogplay::cpu::DynarmicCpu cpu(fixture.bus);
    cpu.SetHostCallHook(fixture.boundary.FastHostCallHook());
    ogplay::cpu::A32State state;
    state.SetState(ogplay::cpu::ExecutionState::thumb);
    state.SetThreadId(1U);
    state.SetRegister(ogplay::cpu::CoreRegister::pc, address->Value() & ~UINT32_C(1));
    state.SetRegister(ogplay::cpu::CoreRegister::lr, return_trap.Value() | UINT32_C(1));
    state.SetRegister(ogplay::cpu::CoreRegister::sp, fixture.stack.Value());
    cpu.SetState(state);

    const auto stopped = cpu.Run(16U);
    CHECK(stopped.reason == ogplay::cpu::RunStopReason::supervisor_call);
    CHECK(stopped.immediate == 1U);
    CHECK(cpu.GetState().Register(ogplay::cpu::CoreRegister::r0) == 1U);
}

TEST_CASE("Android renewable fast boundary leaves watchdog-renewing exports to the runner") {
    using ogplay::runtime::detail::RenewsAndroidBoundaryWatchdog;
    CHECK(RenewsAndroidBoundaryWatchdog("libEGL.so", "eglSwapBuffers"));
    CHECK(RenewsAndroidBoundaryWatchdog("libOpenSLES.so", "$BufferQueue.Enqueue"));
    CHECK_FALSE(RenewsAndroidBoundaryWatchdog("libEGL.so", "eglGetDisplay"));
    CHECK_FALSE(RenewsAndroidBoundaryWatchdog("libGLESv2.so", "glDrawArrays"));

    BoundaryFixture fixture;
    const ogplay::memory::GuestAddress return_trap{0x6e102000U};
    fixture.memory.Map({return_trap, fixture.memory.PageSize()},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    fixture.bus.Write16(return_trap, 0xdf01U);
    fixture.memory.Protect({return_trap, fixture.memory.PageSize()},
                           ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::execute);
    ogplay::cpu::DynarmicCpu cpu(fixture.bus);
    cpu.SetHostCallHook(fixture.boundary.RenewableFastHostCallHook());
    const auto run = [&](const std::string_view name) {
        const auto address = fixture.boundary.Symbols().Lookup("libEGL.so", name);
        REQUIRE(address.has_value());
        ogplay::cpu::A32State state;
        state.SetState(ogplay::cpu::ExecutionState::thumb);
        state.SetThreadId(1U);
        state.SetRegister(ogplay::cpu::CoreRegister::pc, address->Value() & ~UINT32_C(1));
        state.SetRegister(ogplay::cpu::CoreRegister::lr, return_trap.Value() | UINT32_C(1));
        state.SetRegister(ogplay::cpu::CoreRegister::sp, fixture.stack.Value());
        cpu.SetState(state);
        return std::pair{cpu.Run(16U), address->Value() & ~UINT32_C(1)};
    };

    // Idle exports complete inside Run and stop only at the return trap.
    const auto [idle, idle_thunk] = run("eglGetDisplay");
    CHECK(idle.reason == ogplay::cpu::RunStopReason::supervisor_call);
    CHECK(idle.immediate == 1U);
    CHECK(cpu.GetState().Register(ogplay::cpu::CoreRegister::r0) == 1U);
    // A renewing export stops at its own thunk for the slow consumer.
    const auto [renewing, renewing_thunk] = run("eglSwapBuffers");
    CHECK(renewing.reason == ogplay::cpu::RunStopReason::supervisor_call);
    CHECK(renewing.immediate == 2U);
    CHECK(renewing.pc.Value() == renewing_thunk);
    static_cast<void>(idle_thunk);
}

TEST_CASE("Android boundary fast and slow failures preserve memory fault identity") {
    BoundaryFixture fixture;
    const auto address = fixture.boundary.Symbols().Lookup("libEGL.so", "eglInitialize");
    REQUIRE(address.has_value());

    std::string slow_message;
    try {
        static_cast<void>(fixture.Call("libEGL.so", "eglInitialize", {1U, 0x12345000U, 0U, 0U}));
        FAIL("slow boundary call did not fault");
    } catch (const ogplay::memory::MemoryFault& error) {
        slow_message = error.what();
    }

    ogplay::cpu::DynarmicCpu cpu(fixture.bus);
    cpu.SetHostCallHook(fixture.boundary.FastHostCallHook());
    ogplay::cpu::A32State state;
    state.SetState(ogplay::cpu::ExecutionState::thumb);
    state.SetThreadId(1U);
    state.SetRegister(ogplay::cpu::CoreRegister::pc, address->Value() & ~UINT32_C(1));
    state.SetRegister(ogplay::cpu::CoreRegister::r0, 1U);
    state.SetRegister(ogplay::cpu::CoreRegister::r1, 0x12345000U);
    state.SetRegister(ogplay::cpu::CoreRegister::sp, fixture.stack.Value());
    cpu.SetState(state);
    const auto stopped = cpu.Run(4U);
    REQUIRE(stopped.reason == ogplay::cpu::RunStopReason::host_call_fault);
    try {
        static_cast<void>(fixture.boundary.Handle(cpu, stopped));
        FAIL("fast boundary fault was not restored");
    } catch (const ogplay::memory::MemoryFault& error) {
        CHECK(std::string(error.what()) == slow_message);
        CHECK(error.Address() == ogplay::memory::GuestAddress{0x12345000U});
        CHECK(error.ThreadId() == 1U);
    }

    using namespace ogplay;
    using namespace runtime;
    const memory::GuestAddress caller{0x12000U};
    state.SetRegister(cpu::CoreRegister::lr, caller.Value() | 1U);
    cpu.SetState(state);
    loader::Elf32LinkModule module;
    module.name = "apk-native-name.so";
    module.dynamic.soname = "libcaller.so";
    module.load_bias = memory::GuestAddress{0x10000U};
    module.load_ranges.emplace_back(caller, 4096);
    loader::Elf32LinkNamespace modules;
    modules.modules.push_back(std::move(module));
    const A32GuestFaultContext diagnostics{
        &fixture.memory, [&](memory::GuestAddress pc) { return loader::DescribeElf32ModuleAddress(modules, pc); }};
    auto dispatcher = CreateAndroidArmSyscallDispatcher(fixture.ledger);
    GuestThreadLifecycle lifecycle;
    lifecycle.Register(1);
    cpu::FutexTable futex;
    try {
        static_cast<void>(RunAndroidArmGuestThread(
            cpu, dispatcher, lifecycle, fixture.bus, futex, 4U,
            [&](cpu::Cpu& active, const cpu::RunResult& trap) {
                return fixture.boundary.HandleWithProgress(active, trap);
            },
            diagnostics));
        FAIL("guest runner did not report the host call fault");
    } catch (const A32GuestHostCallError& report) {
        const std::string_view message = report.what();
        CHECK(message.find("pc=0x") != std::string_view::npos);
        CHECK(message.find("lr=0x00012001 (libcaller.so+0x2000)") != std::string_view::npos);
        CHECK(message.find("fault:     address=0x12345000") != std::string_view::npos);
        CHECK(message.find("thread:    guest=1") != std::string_view::npos);
        REQUIRE_THROWS_AS(std::rethrow_if_nested(report), memory::MemoryFault);
    }
}

TEST_CASE("Android boundary decodes dense HLE thunks in constant time") {
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols();
    const auto descriptors = ogplay::runtime::detail::BuildAndroidBoundaryDescriptors(symbols);
    REQUIRE(descriptors.size() != symbols.size());
    const auto address = symbols.front().address.Value();
    CHECK(ogplay::runtime::detail::DecodeAndroidBoundaryThunk(address, descriptors) == &descriptors.front());
    CHECK(ogplay::runtime::detail::DecodeAndroidBoundaryThunk(address & ~1U, descriptors) == &descriptors.front());
    CHECK(ogplay::runtime::detail::DecodeAndroidBoundaryThunk((address & ~1U) + 2U, descriptors) == nullptr);
    CHECK(ogplay::runtime::detail::DecodeAndroidBoundaryThunk(0x6FFFFFFEU, descriptors) == nullptr);

    ogplay::runtime::BionicHleSymbolProvider provider(symbols);
    constexpr std::size_t iterations = 1'000'000U;
    std::size_t decoded{};
    const auto decode_begin = std::chrono::steady_clock::now();
    for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
        decoded += ogplay::runtime::detail::DecodeAndroidBoundaryThunk(address, descriptors) != nullptr ? 1U : 0U;
    }
    const auto decode_elapsed = std::chrono::steady_clock::now() - decode_begin;
    std::size_t resolved{};
    const auto resolve_begin = std::chrono::steady_clock::now();
    for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
        resolved += provider.Resolve(address).has_value() ? 1U : 0U;
    }
    const auto resolve_elapsed = std::chrono::steady_clock::now() - resolve_begin;
    INFO("decode_us=" << std::chrono::duration_cast<std::chrono::microseconds>(decode_elapsed).count() << " resolve_us="
                      << std::chrono::duration_cast<std::chrono::microseconds>(resolve_elapsed).count());
    CHECK(decoded == iterations);
    CHECK(resolved == iterations);
}

TEST_CASE("Virtual SO end-to-end host call benchmark records ABI shapes") {
    BoundaryFixture fixture;
    const ogplay::memory::GuestAddress return_trap{0x6e102000U};
    fixture.memory.Map({return_trap, fixture.memory.PageSize()},
                       ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    fixture.bus.Write16(return_trap, 0xdf01U);
    fixture.memory.Protect({return_trap, fixture.memory.PageSize()},
                           ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::execute);

    const auto run_fast = [&](const std::string_view library, const std::string_view symbol,
                              const std::array<std::uint32_t, 4> registers,
                              const std::span<const std::uint32_t> stack_words, const std::size_t iterations) {
        const auto address = fixture.boundary.Symbols().Lookup(library, symbol);
        REQUIRE(address.has_value());
        std::array<std::byte, 20> stack_bytes{};
        for (std::size_t word = 0; word < stack_words.size(); ++word) {
            for (std::size_t byte = 0; byte < 4U; ++byte) {
                stack_bytes[word * 4U + byte] = static_cast<std::byte>(stack_words[word] >> (byte * 8U));
            }
        }
        if (!stack_words.empty()) {
            fixture.memory.Write(fixture.stack, std::span(stack_bytes).first(stack_words.size() * 4U), 1U);
        }
        ogplay::cpu::DynarmicCpu cpu(fixture.bus);
        cpu.SetHostCallHook(fixture.boundary.FastHostCallHook());
        ogplay::cpu::A32State state;
        state.SetState(ogplay::cpu::ExecutionState::thumb);
        state.SetThreadId(1U);
        state.SetRegister(ogplay::cpu::CoreRegister::pc, address->Value() & ~UINT32_C(1));
        state.SetRegister(ogplay::cpu::CoreRegister::lr, return_trap.Value() | UINT32_C(1));
        state.SetRegister(ogplay::cpu::CoreRegister::sp, fixture.stack.Value());
        for (std::size_t index = 0; index < registers.size(); ++index) {
            state.SetRegister(static_cast<ogplay::cpu::CoreRegister>(index), registers[index]);
        }
        const auto begin = std::chrono::steady_clock::now();
        for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
            cpu.SetState(state);
            const auto stopped = cpu.Run(16U);
            REQUIRE(stopped.reason == ogplay::cpu::RunStopReason::supervisor_call);
            REQUIRE(stopped.immediate == 1U);
        }
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
    };

    constexpr std::size_t host_iterations = 2'000U;
    const auto zero_us = run_fast("libandroid.so", "AConfiguration_new", {}, {}, host_iterations);
    const auto four_us =
        run_fast("libandroid.so", "ANativeWindow_setBuffersGeometry", {1U, 2U, 3U, 4U}, {}, host_iterations);
    const auto benchmark_looper = fixture.Call("libandroid.so", "ALooper_prepare", {1});
    const std::array stack_words{5U, 6U};
    const auto stack_us =
        run_fast("libandroid.so", "ALooper_addFd", {benchmark_looper, 2U, 3U, 4U}, stack_words, host_iterations);

    fixture.boundary.OpenManagedSurface();
    const auto gles_us = run_fast("libGLESv2.so", "glClearColor",
                                  {std::bit_cast<std::uint32_t>(0.1F), std::bit_cast<std::uint32_t>(0.2F),
                                   std::bit_cast<std::uint32_t>(0.3F), std::bit_cast<std::uint32_t>(1.0F)},
                                  {}, 500U);
    fixture.boundary.CloseManagedSurface();

    std::array<std::uint32_t, host_iterations> configs{};
    const auto slow_begin = std::chrono::steady_clock::now();
    for (auto& config : configs)
        config = fixture.Call("libandroid.so", "AConfiguration_new");
    const auto slow_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - slow_begin).count();
    // API 19 AConfiguration_new allocates an independent object on each call.
    std::ranges::sort(configs);
    REQUIRE(configs.front() != 0U);
    REQUIRE(std::ranges::adjacent_find(configs) == configs.end());
    for (const auto config : configs)
        fixture.Call("libandroid.so", "AConfiguration_delete", {config});
    INFO("host_call_benchmark_us iterations=" << host_iterations << " zero=" << zero_us << " four_word=" << four_us
                                              << " stack_6word=" << stack_us << " gles_500=" << gles_us
                                              << " forced_slow=" << slow_us);
    CHECK(zero_us >= 0);
    CHECK(four_us >= 0);
    CHECK(stack_us >= 0);
    CHECK(gles_us >= 0);
    CHECK(slow_us >= 0);
}

TEST_CASE("Android boundary descriptors carry module-local ids") {
    const auto symbols = ogplay::runtime::detail::BuildAndroidBoundarySymbols();
    const auto descriptors = ogplay::runtime::detail::BuildAndroidBoundaryDescriptors(symbols);
    const auto descriptor_for = [&](const std::string_view library, const std::string_view name) {
        for (const auto& descriptor : descriptors) {
            if (descriptor.library == library && descriptor.name == name) {
                return &descriptor;
            }
        }
        return static_cast<const ogplay::runtime::detail::HleThunkDescriptor*>(nullptr);
    };

    const auto* android = descriptor_for("libandroid.so", "ALooper_prepare");
    REQUIRE(android != nullptr);
    CHECK(android->local_id == 5U);

    const auto* gles2 = descriptor_for("libGLESv2.so", "glDrawElements");
    REQUIRE(gles2 != nullptr);
    CHECK(gles2->local_id == 41U);

    const auto* gles1 = descriptor_for("libGLESv1_CM.so", "glDrawElements");
    REQUIRE(gles1 != nullptr);
    CHECK(gles1->local_id == 36U);
    CHECK(gles1->parameter_count == 4U);

    const auto* bounds = descriptor_for("libGLESv1_CM.so", "glColorPointerBounds");
    REQUIRE(bounds != nullptr);
    CHECK(bounds->local_id == 148U);
    const auto* get_mapped = descriptor_for("libGLESv1_CM.so", "glGetBufferPointervOES");
    REQUIRE(get_mapped != nullptr);
    CHECK(get_mapped->local_id != 0U);
    const auto* map = descriptor_for("libGLESv1_CM.so", "glMapBufferOES");
    REQUIRE(map != nullptr);
    CHECK(map->local_id != 0U);
    const auto* unmap = descriptor_for("libGLESv1_CM.so", "glUnmapBufferOES");
    REQUIRE(unmap != nullptr);
    CHECK(unmap->local_id != 0U);
    CHECK(get_mapped->local_id != map->local_id);
    CHECK(map->local_id != unmap->local_id);
    CHECK(get_mapped->local_id != unmap->local_id);

    const auto* tex_image = descriptor_for("libGLESv2.so", "glTexImage2D");
    REQUIRE(tex_image != nullptr);
    CHECK(tex_image->parameter_count == 9U);

    const auto* add_fd = descriptor_for("libandroid.so", "ALooper_addFd");
    REQUIRE(add_fd != nullptr);
    CHECK(add_fd->parameter_count == 6U);
}

TEST_CASE("A32 call frame bulk decodes register and stack arguments") {
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress stack{0x6e200000U};
    memory.Map({stack, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::array<std::uint32_t, 5> stack_words{0x44444444U, 0x55555555U, 0x66666666U, 0x77777777U, 0x88888888U};
    std::array<std::byte, stack_words.size() * sizeof(std::uint32_t)> bytes{};
    for (std::size_t word = 0; word < stack_words.size(); ++word) {
        for (std::size_t byte = 0; byte < sizeof(std::uint32_t); ++byte) {
            bytes[word * sizeof(std::uint32_t) + byte] = static_cast<std::byte>(stack_words[word] >> (byte * 8U));
        }
    }
    memory.Write(stack, bytes, 71);

    ogplay::cpu::A32State state;
    state.SetThreadId(71);
    state.SetRegister(ogplay::cpu::CoreRegister::r0, 0x00000000U);
    state.SetRegister(ogplay::cpu::CoreRegister::r1, 0x11111111U);
    state.SetRegister(ogplay::cpu::CoreRegister::r2, 0x22222222U);
    state.SetRegister(ogplay::cpu::CoreRegister::r3, 0x33333333U);
    state.SetRegister(ogplay::cpu::CoreRegister::sp, stack.Value());
    state.SetRegister(ogplay::cpu::CoreRegister::lr, 0xabcdef01U);
    const ogplay::runtime::A32CallFrame call(memory, state, 9U);
    REQUIRE(call.Arguments().size() == 9U);
    for (std::size_t index = 0; index < call.Arguments().size(); ++index) {
        CHECK(call.Argument(index) == static_cast<std::uint32_t>(index) * 0x11111111U);
    }
    CHECK(call.ThreadId() == 71U);
    CHECK(call.LinkRegister() == 0xabcdef01U);
    CHECK(call.Scalar<std::int32_t>(1) == std::bit_cast<std::int32_t>(0x11111111U));
    CHECK(call.Pointer<std::uint32_t>(2).Address() == ogplay::memory::GuestAddress{0x22222222U});
    CHECK(call.CString(3).Address() == ogplay::memory::GuestAddress{0x33333333U});
    CHECK_THROWS_AS(static_cast<void>(call.Argument(9U)), std::out_of_range);
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::runtime::A32CallFrame(memory, state, ogplay::runtime::kMaximumA32CallArguments + 1U)),
        std::length_error);
}

TEST_CASE("DVM-342 AConfiguration reads distinct language and region from device facts") {
    using ogplay::runtime::DeviceLocale;
    auto context = std::make_shared<ogplay::runtime::DexVmAndroidContext>();
    for (const auto& codes : {std::pair{"en", "US"}, std::pair{"fr", "CA"}, std::pair{"tr", "TR"}}) {
        BoundaryFixture fixture;
        context->locale_language = codes.first;
        context->locale_region = codes.second;
        fixture.boundary.SetDeviceLocaleProvider(
            [context] { return DeviceLocale(context->locale_language, context->locale_region); });
        for (const auto& entry : {std::pair{"AConfiguration_getLanguage", codes.first},
                                  std::pair{"AConfiguration_getCountry", codes.second}}) {
            const auto config = fixture.Call("libandroid.so", "AConfiguration_new");
            static_cast<void>(fixture.Call("libandroid.so", entry.first, {config, fixture.output.Value()}));
            CHECK(fixture.bus.Read8(fixture.output) == static_cast<std::uint8_t>(entry.second[0]));
            CHECK(fixture.bus.Read8(ogplay::memory::GuestAddress{fixture.output.Value() + 1U}) ==
                  static_cast<std::uint8_t>(entry.second[1]));
        }
    }
    for (const auto& codes : {std::pair{"EN", "US"}, {"eng", "US"}, {"en", "us"}, {"en", "USA"}, {"", "US"}}) {
        context->locale_language = codes.first;
        context->locale_region = codes.second;
        CHECK_THROWS_AS(static_cast<void>(ogplay::runtime::AndroidCoreIntrinsicServices(context)),
                        std::invalid_argument);
    }
}

TEST_CASE("API19 NDK configuration fields round trip and compare with resource qualifiers") {
    using namespace ogplay;
    BoundaryFixture f;
    const auto call = [&](std::string_view name, std::array<std::uint32_t, 4> args = {}) {
        return f.Call("libandroid.so", std::string("AConfiguration_") + std::string(name), args);
    };
    const auto base = call("new");
    const auto requested = call("new");
    const auto generic = call("new");
    constexpr std::array values{
        std::pair{"Mcc", 310U},
        std::pair{"Mnc", 260U},
        std::pair{"Orientation", 2U},
        std::pair{"Touchscreen", 3U},
        std::pair{"Density", 320U},
        std::pair{"Keyboard", 2U},
        std::pair{"Navigation", 4U},
        std::pair{"KeysHidden", 3U},
        std::pair{"NavHidden", 2U},
        std::pair{"SdkVersion", 19U},
        std::pair{"ScreenSize", 3U},
        std::pair{"ScreenLong", 2U},
        std::pair{"UiModeType", 4U},
        std::pair{"UiModeNight", 1U},
        std::pair{"ScreenWidthDp", 640U},
        std::pair{"ScreenHeightDp", 360U},
        std::pair{"SmallestScreenWidthDp", 360U},
        std::pair{"LayoutDirection", 2U},
    };
    for (const auto& [name, value] : values) {
        CAPTURE(name);
        CHECK(call(std::string("get") + name, {base}) == 0);
        call(std::string("set") + name, {base, value});
    }
    // Check together after setting all fields, including the shared bitfields.
    for (const auto& [name, value] : values) {
        CAPTURE(name);
        CHECK(call(std::string("get") + name, {base}) == value);
    }

    const auto locale = f.output.Add(f.memory.PageSize() - 2);
    f.memory.Write(locale, std::array{std::byte{'p'}, std::byte{'t'}});
    call("setLanguage", {base, locale.Value()});
    f.memory.Write(locale, std::array{std::byte{'B'}, std::byte{'R'}});
    call("setCountry", {base, locale.Value()});
    call("getLanguage", {base, f.output.Value()});
    call("getCountry", {base, f.output.Add(2).Value()});
    CHECK(f.bus.Read32(f.output) == 0x52427470);

    call("copy", {requested, base});
    CHECK(call("diff", {base, requested}) == 0);
    CHECK(call("match", {base, requested}) == 1);
    CHECK(call("isBetterThan", {base, generic, requested}) == 1);
    CHECK(call("isBetterThan", {generic, base, requested}) == 0);
    CHECK(call("isBetterThan", {base, generic, 0}) == 1);

    call("setMnc", {requested, 261});
    CHECK(call("diff", {base, requested}) == 1);  // API19 diff uses CONFIG_MCC for MNC.
    CHECK(call("match", {base, requested}) == 0);
    call("setLayoutDirection", {requested, 1});
    call("setScreenLong", {requested, 1});
    call("setUiModeNight", {requested, 2});
    call("setNavHidden", {requested, 1});
    call("setScreenWidthDp", {requested, 600});
    CHECK(call("diff", {base, requested}) == (0x0001 | 0x4000 | 0x0800 | 0x1000 | 0x0020 | 0x0200));

    CHECK_THROWS(call("setLanguage", {base, 0}));
    call("delete", {base});
    CHECK_THROWS(call("copy", {requested, base}));
    CHECK_THROWS(call("getMnc", {base}));
}
