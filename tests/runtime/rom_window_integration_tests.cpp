#include "dexvm/boot_dex.h"
#include "native_library_fixture.h"
#include "frontend/game/run_game_vfs.h"
#include "runtime/integration/dexvm_android/rom_activity.h"
#include "runtime/integration/dexvm_android/rom_window.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>

#include <doctest/doctest.h>

#include "ogplay/loader/apk.h"
#include "ogplay/frontend/run_apk_progress.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/video/ffmpeg_video_player.h"

namespace {
using namespace ogplay;
using namespace ogplay::runtime;
using test::native_library::ReadPayloadBytes;

const auto fixture_root = std::filesystem::path(OGPLAY_SOURCE_DIR) / "tests/fixtures/ui";

struct RomWindowApp {
    base::CapabilityLedger ledger;
    base::Logger logger;
    VirtualFileSystem filesystem;
    std::shared_ptr<DexVmAndroidContext> context;
    std::atomic<std::uint64_t> host_ns{1'000'000'000};
    std::unique_ptr<session::AndroidAppProcess> app;
    std::optional<AndroidBoundaryFrame> image;

    explicit RomWindowApp(std::string_view activity, bool realtime = false, bool host_webview = true,
                          int entry_orientation = -1, unsigned width = 320, unsigned height = 400) {
        const auto android = std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/android/19";
        context = AssembleAndroidContext(ReadBootClasspath(android / "framework"));
        context->host_webview_enabled = host_webview;
        context->framework_resource_apk = android / "framework/framework-res.apk";
        context->icu_common_data = android / "icu/icudt51l.dat";
        context->system_font_source = frontend::MountApi19SystemPayload(filesystem, android);
        if (video::FfmpegAvailable())
            context->video_source_player_factory = video::MakeFfmpegVideoSourcePlayerFactory();

        std::ifstream apk(fixture_root / "rom_window.apk", std::ios::binary);
        REQUIRE(apk);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(apk), {}};
        const auto data = std::as_bytes(std::span{bytes});
        context->apk_bytes = ogplay::test::OwnedMapping(std::vector<std::byte>(data.begin(), data.end()));
        context->archive = loader::ParseApkArchive(context->apk_bytes.bytes);
        auto manifest = loader::ParseAndroidBinaryManifest(
            loader::ReadApkEntry(context->apk_bytes.bytes, context->archive, "AndroidManifest.xml"));
        const auto name = manifest.package + "." + std::string(activity);
        const auto launch_filters = manifest.activity_components.front().intent_filters;
        for (auto& component : manifest.activity_components) {
            component.intent_filters.clear();
            if (component.name == name) {
                component.intent_filters = launch_filters;
                if (entry_orientation != -1) component.screen_orientation = entry_orientation;
            }
        }
        manifest.launcher_activity = name;
        const auto dex = loader::ReadApkEntry(context->apk_bytes.bytes, context->archive, "classes.dex");
        std::vector<std::vector<std::byte>> module_bytes;
        std::vector<BionicModuleSource> modules;
        for (const auto soname : SelectBionicProfile(19).guest_libraries) {
            module_bytes.push_back(ReadPayloadBytes("lib/" + std::string(soname)));
            modules.push_back({std::string(soname), module_bytes.back()});
        }
        session::AndroidAppProcessRequest request;
        request.context = context;
        request.boundary_options.async_present_readback = realtime;
        request.manifest = std::move(manifest);
        request.system_libraries = modules;
        for (const auto byte : dex)
            request.dex_bytes.push_back(std::to_integer<std::uint8_t>(byte));
        request.boot_dex_files = BootClasspathDexFiles(context->boot_classpath);
        request.filesystem = &filesystem;
        request.surface_width = width;
        request.surface_height = height;
        request.platform.android_id = "0123456789abcdef";
        request.ledger = &ledger;
        request.logger = &logger;
#if defined(_WIN32)
        request.backend = {gles::AngleRenderer::d3d11, gles::AngleDevice::hardware};
#elif defined(__APPLE__)
        request.backend = {gles::AngleRenderer::metal, gles::AngleDevice::hardware};
#else
        request.backend = {gles::AngleRenderer::vulkan, gles::AngleDevice::hardware};
#endif
        app = session::AndroidAppProcess::Create(std::move(request));
        app->ActivityLifecycle().SetRealtimeVideoClock(realtime);
        // Realtime steps retain the fractional nanosecond increment in the published clock.
        if (realtime) app->ActivityLifecycle().SetRealtimeTimeSourceForTesting([this] { return host_ns.load(); });
        app->StartApplication();
        REQUIRE(app->StartLauncherActivity().state == session::LifecycleRunState::running);
    }

    void Step(unsigned frames = 1) {
        for (unsigned i = 0; i < frames; ++i) {
            host_ns += 16'000'001;
            REQUIRE(app->ActivityLifecycle().StepFrame().state == session::LifecycleRunState::running);
            if (auto frame = app->NativeProcess().TakeLatestFrame()) image = std::move(frame);
        }
    }

    void Click(float x, float y) {
        for (bool down : {true, false}) {
            app->ActivityLifecycle().QueueInput(
                {.type = AndroidBoundaryInputType::pointer_button, .x = x, .y = y, .pressed = down});
            Step();
        }
        Step();
    }

    void Key(int code) {
        for (bool down : {true, false}) {
            app->ActivityLifecycle().QueueInput({.type = AndroidBoundaryInputType::key, .code = code, .pressed = down});
            Step();
        }
        Step();
    }

    std::array<int, 4> Pixel(unsigned x, unsigned y) const {
        REQUIRE(image);
        const auto pixels = image->Pixels();
        const auto at = (static_cast<std::size_t>(y) * image->width + x) * 4;
        REQUIRE(at + 4 <= pixels.size());
        return {pixels[at], pixels[at + 1], pixels[at + 2], pixels[at + 3]};
    }

    int Read(std::string_view activity, const char* name) {
        auto& vm = app->DexVm().Vm();
        const dexvm::VmExecutionLockScope lock(vm.ExecutionLock());
        auto& linker = vm.Linker();
        const auto type = linker.ResolveDescriptor("Lorg/ogplay/fixture/window/" + std::string(activity) + ";");
        const auto field = linker.FindFieldRecursive(type, name, "I");
        REQUIRE(field);
        return static_cast<int>(linker.Class(type).static_storage[linker.Field(*field).slot]);
    }

    void Command(int orientation, int watcher_command = 0) {
        auto& vm = app->DexVm().Vm();
        {
            const dexvm::VmExecutionLockScope lock(vm.ExecutionLock());
            const auto type = vm.Linker().ResolveDescriptor("Lorg/ogplay/fixture/window/ConfigActivity;");
            for (const auto& [name, value] :
                 {std::pair{"nextOrientation", orientation}, std::pair{"watcherCommand", watcher_command}}) {
                const auto field = vm.Linker().FindFieldRecursive(type, name, "I");
                REQUIRE(field);
                vm.Linker().MutableClass(type).static_storage[vm.Linker().Field(*field).slot] =
                    static_cast<std::uint32_t>(value);
            }
        }
        Click(100, 100);
        Step(3);
    }

    std::uint64_t Windows() {
        const auto windows = TrySnapshotAndroidUi(app->DexVm().Vm(), *context);
        REQUIRE(windows);
        return windows->windows;
    }
};
}  // namespace

TEST_CASE("P3 ROM ViewRootImpl posts a software frame and preserves pixels outside invalidate") {
    RomWindowApp fixture("WindowActivity");
    CHECK(fixture.Read("WindowActivity", "entryOrientation") == 1);
    CHECK(fixture.context->requested_activity_orientation.load() == 9);
    for (int i = 0; i < 3 && !fixture.image; ++i)
        fixture.Step();
    REQUIRE(fixture.image);
    CHECK(fixture.Pixel(12, 12) == std::array{248, 162, 42, 255});
    CHECK(fixture.Pixel(30, 30) == std::array{27, 57, 93, 255});
    fixture.Click(12, 12);
    CHECK(fixture.context->requested_activity_orientation.load() == 9);
    CHECK(fixture.Pixel(12, 12) == std::array{112, 220, 114, 255});
    CHECK(fixture.Pixel(30, 30) == std::array{27, 57, 93, 255});
    CHECK(fixture.app->Stop().state == ogplay::session::LifecycleRunState::stopped);
}

TEST_CASE("P3 ROM EditText accepts SDL input context commits and Android backspace") {
    RomWindowApp fixture("WidgetsActivity");
    fixture.Step(2);
    fixture.Click(40, 24);
    CHECK(fixture.Read("WidgetsActivity", "imeAccepted") == 1);
    REQUIRE(fixture.context->host_ime_visible.load());
    QueueAndroidTextEvent(*fixture.context, "a", true);
    fixture.Step();
    CHECK(fixture.Read("WidgetsActivity", "textLength") == 1);
    QueueAndroidTextEvent(*fixture.context, "b", false);
    fixture.Step();
    CHECK(fixture.Read("WidgetsActivity", "lastCharacter") == 'b');
    fixture.Key(67);
    CHECK(fixture.Read("WidgetsActivity", "activityKeys") == 12);
    CHECK(fixture.Read("WidgetsActivity", "textLength") == 0);
}

TEST_CASE("P3 ROM EditText receives the host Return as the soft keyboard Enter") {
    RomWindowApp fixture("WidgetsActivity");
    fixture.Step(2);
    fixture.Click(40, 24);
    REQUIRE(fixture.context->host_ime_visible.load());
    // API19 InputMethodService.sendKeyChar('\n'): the editor's DONE action reaches its listener.
    QueueAndroidTextEnter(*fixture.context);
    fixture.Step();
    CHECK(fixture.Read("WidgetsActivity", "editorActions") == 6);
    CHECK(fixture.Read("WidgetsActivity", "activityKeys") == 0);
    // IME_FLAG_NO_ENTER_ACTION: a soft-keyboard KEYCODE_ENTER down/up pair instead.
    QueueAndroidTextEnter(*fixture.context);
    fixture.Step();
    CHECK(fixture.Read("WidgetsActivity", "activityKeys") == 12);
    CHECK(fixture.Read("WidgetsActivity", "enterFlags") == 0x6);
    CHECK(fixture.Read("WidgetsActivity", "editorActions") == 699);
}

TEST_CASE("P3 ROM Dialog and AlertDialog own the foreground until dismissed") {
    RomWindowApp fixture("WidgetsActivity");
    fixture.Step(2);
    REQUIRE(fixture.Windows() == 1);
    const auto activity_center = fixture.Pixel(160, 200);
    fixture.Click(40, 72);
    REQUIRE(fixture.Windows() == 2);
    CHECK(fixture.Pixel(160, 200) != activity_center);
    REQUIRE(fixture.Read("WidgetsActivity", "dialogY") > 0);
    fixture.Click(static_cast<float>(fixture.Read("WidgetsActivity", "dialogX")),
                  static_cast<float>(fixture.Read("WidgetsActivity", "dialogY")));
    CHECK(fixture.Read("WidgetsActivity", "dialogClicks") == 1);
    CHECK(fixture.Windows() == 1);
    fixture.Click(40, 72);
    REQUIRE(fixture.Windows() == 2);
    fixture.Key(4);
    CHECK(fixture.Read("WidgetsActivity", "dialogKeys") == 12);
    CHECK(fixture.Read("WidgetsActivity", "cancelled") == 1);
    CHECK(fixture.Windows() == 1);
    fixture.Click(40, 120);
    REQUIRE(fixture.Windows() == 2);
    REQUIRE(fixture.Read("WidgetsActivity", "alertY") > 0);
    fixture.Click(static_cast<float>(fixture.Read("WidgetsActivity", "alertX")),
                  static_cast<float>(fixture.Read("WidgetsActivity", "alertY")));
    CHECK(fixture.Read("WidgetsActivity", "alertClicks") == 1);
    CHECK(fixture.Windows() == 1);
    fixture.Click(40, 120);
    REQUIRE(fixture.Windows() == 2);
    fixture.Key(4);
    CHECK(fixture.Read("WidgetsActivity", "cancelled") == 2);
    CHECK(fixture.Windows() == 1);
}

TEST_CASE("P3 ROM PopupWindow Spinner and Toast use WindowManager sessions") {
    RomWindowApp fixture("WidgetsActivity");
    fixture.Step(2);
    fixture.Click(40, 168);
    REQUIRE(fixture.Windows() == 2);
    fixture.Click(40, 210);
    CHECK(fixture.Read("WidgetsActivity", "popupClicks") == 1);
    fixture.Click(40, 216);
    REQUIRE(fixture.Windows() == 2);
    fixture.Key(4);
    CHECK(fixture.Windows() == 1);
    fixture.Click(40, 264);
    REQUIRE(fixture.Windows() == 2);
    fixture.Step(126);
    CHECK(fixture.Windows() == 1);
    fixture.Click(40, 264);
    REQUIRE(fixture.Windows() == 2);
    fixture.Step(126);
    REQUIRE(fixture.Windows() == 2);
    fixture.Step(94);
    CHECK(fixture.Windows() == 1);
}

TEST_CASE("P3 ROM ActivityThread delivers results and orders suspend and restart") {
    RomWindowApp fixture("WidgetsActivity");
    fixture.Step(2);
    CHECK(fixture.Read("WidgetsActivity", "lifecycle") == 12);
    static_cast<void>(fixture.app->ActivityLifecycle().Suspend());
    CHECK(fixture.Read("WidgetsActivity", "lifecycle") == 1234);
    static_cast<void>(fixture.app->ActivityLifecycle().Resume());
    fixture.Step(2);
    CHECK(fixture.Read("WidgetsActivity", "lifecycle") == 1234512);
    fixture.Click(40, 312);
    fixture.Step(2);
    fixture.Click(100, 150);
    fixture.Step(2);
    CHECK(fixture.Read("WidgetsActivity", "result") == 41);
}

TEST_CASE("P3 ROM slow Activity callbacks do not end a realtime session") {
    using namespace dexvm;
    RomWindowApp fixture("WidgetsActivity", true);
    auto& lifecycle = fixture.app->ActivityLifecycle();
    auto& vm = fixture.app->DexVm().Vm();
    auto& linker = vm.Linker();
    std::atomic<bool> release{};
    std::atomic<int> entered{}, finished{};
    const auto base = linker.ResolveDescriptor("Landroid/app/Activity;");
    const auto super_slot = linker.FindVtableIndex(base, "onResume", "()V");
    REQUIRE(super_slot);
    const auto type = linker.ResolveDescriptor("Lorg/ogplay/fixture/window/WidgetsActivity;");
    const auto slot = linker.FindVtableIndex(type, "onResume", "()V");
    REQUIRE(slot);
    {
        const VmExecutionLockScope execution(vm.ExecutionLock());
        auto& method = linker.MutableMethod(linker.Class(type).vtable[*slot]);
        method.kind = MethodKind::intrinsic;
        method.implementation = [&, super = linker.Class(base).vtable[*super_slot]](IntrinsicContext& call) {
            REQUIRE_FALSE(vm.Call(super, std::array{VmValue::Ref(call.receiver)}).exception.IsValid());
            ++entered;
            // Like a game that waits for its server on the main thread.
            const auto depth = vm.ExecutionLock().ReleaseForBlocking();
            const auto give_up = hal::Clock::SteadyTimestampNs() + 20'000'000'000;
            while (!release && hal::Clock::SteadyTimestampNs() < give_up)
                hal::SleepPreciseNs(1'000'000);
            vm.ExecutionLock().ReacquireAfterBlocking(depth);
            ++finished;
            return VmValue::Void();
        };
    }
    static_cast<void>(lifecycle.Suspend());
    CHECK(lifecycle.Resume().state == session::LifecycleRunState::running);
    REQUIRE(entered == 1);
    CHECK(finished == 0);
    fixture.Step(3);
    // Leaving again before the callback returned is an ordinary switch, in the order requested.
    lifecycle.SetStopBudgetForTesting(50'000'000);
    CHECK(lifecycle.Suspend().state == session::LifecycleRunState::running);
    CHECK(finished == 0);
    release = true;
    CHECK(lifecycle.Resume().state == session::LifecycleRunState::running);
    CHECK(entered == 2);
    CHECK(finished == 2);
    fixture.Step(2);
    lifecycle.SetStopBudgetForTesting(10'000'000'000);
    CHECK(fixture.app->Stop().state == session::LifecycleRunState::stopped);
}

TEST_CASE("P3 ROM Activity switches keep the last picture until the next Activity has drawn") {
    // Realtime steps do not wait for the launch, so the host sees every state between the two Activities.
    RomWindowApp fixture("WidgetsActivity", true);
    unsigned pictures{}, blanks{};
    const auto step = [&] {
        REQUIRE(fixture.app->ActivityLifecycle().StepFrame().state == session::LifecycleRunState::running);
        // Window pictures are leased; only the synthetic background owns its bytes.
        if (auto frame = fixture.app->NativeProcess().TakeLatestFrame())
            ++(frame->layers || frame->shared_rgba8 ? pictures : blanks);
        hal::SleepPreciseNs(1'000'000);
    };
    // Steps on until the Activity on top has drawn and settled.
    const auto settle = [&](std::size_t depth) {
        const auto resumed = [&] {
            const dexvm::VmExecutionLockScope lock(fixture.app->DexVm().Vm().ExecutionLock());
            const auto& stack = fixture.context->rom_activities->stack;
            return stack.size() == depth && stack.back().resumed;
        };
        for (unsigned i = 0; i < 3000 && !resumed(); ++i)
            step();
        REQUIRE(resumed());
        for (unsigned i = 0; i < 100; ++i)
            step();
    };
    const auto click = [&](float y) {
        for (const bool down : {true, false}) {
            fixture.app->ActivityLifecycle().QueueInput(
                {.type = AndroidBoundaryInputType::pointer_button, .x = 40, .y = y, .pressed = down});
            step();
        }
    };
    const auto depth = [&] {
        const dexvm::VmExecutionLockScope lock(fixture.app->DexVm().Vm().ExecutionLock());
        return fixture.context->rom_activities->stack.size();
    };
    settle(1);
    click(312);
    for (unsigned i = 0; i < 3000 && depth() != 2; ++i)
        step();
    settle(2);
    click(150);
    settle(1);
    CHECK(fixture.Read("WidgetsActivity", "result") == 41);
    CHECK(pictures >= 3);
    CHECK(blanks == 0);
}

TEST_CASE("P3 ROM Activity finish takes dialog focus before pause while host close pauses first") {
    for (const bool finish : {false, true}) {
        INFO("finish=" << finish);
        constexpr auto activity = "ExitFocusActivity";
        RomWindowApp fixture(activity);
        fixture.Step(2);
        const auto decor_gained = fixture.Read(activity, "decorGained");
        REQUIRE(decor_gained > 0);
        fixture.Click(160, 200);
        REQUIRE(fixture.Windows() == 2);
        const auto dialog_gained = fixture.Read(activity, "dialogGained");
        REQUIRE(dialog_gained > decor_gained);
        if (finish) {
            fixture.Key(4);
            fixture.Step(2);
            CHECK(SessionExitRequested(*fixture.context));
        }
        CHECK(fixture.app->Stop().state == session::LifecycleRunState::stopped);
        const auto lost = fixture.Read(activity, "dialogLost");
        const auto paused = fixture.Read(activity, "paused");
        CHECK(lost > dialog_gained);
        if (finish) {
            // AMS hides the finishing Activity before it schedules pause.
            CHECK(lost < paused);
            CHECK(paused < fixture.Read(activity, "destroyed"));
            CHECK(fixture.Windows() == 0);
        } else {
            // Host close follows suspend: pause is scheduled before the windows are hidden.
            CHECK(paused > dialog_gained);
            CHECK(paused < lost);
            // The process stops without Activity.onDestroy; window records remain hidden.
            CHECK(fixture.Read(activity, "destroyed") == 0);
            CHECK(fixture.Windows() == 2);
            CHECK(fixture.context->activities_stopped_for_shutdown);
        }
        const auto windows = TrySnapshotAndroidUi(fixture.app->DexVm().Vm(), *fixture.context);
        REQUIRE(windows);
        CHECK_FALSE(windows->focus.has_value());
        CHECK(fixture.context->rom_windows->system.Layers().empty());
        CHECK(fixture.Read(activity, "lateFocus") == 0);
    }
}

TEST_CASE("P3 capped frame collection presents late window pixels without advancing the guest") {
    RomWindowApp fixture("WindowActivity");
    fixture.Step();
    auto& lifecycle = fixture.app->ActivityLifecycle();
    auto& system = fixture.context->rom_windows->system;
    const auto window = system.Add({.format = 1, .width = 320, .height = 400}, true);
    const auto post = [&](std::uint8_t red) {
        auto pixels = std::make_shared<video::VideoFrame>();
        pixels->width = 320;
        pixels->height = 400;
        pixels->rgba8.assign(320U * 400U * 4U, 255U);
        for (std::size_t i = 0; i < pixels->rgba8.size(); i += 4)
            pixels->rgba8[i] = red;
        system.Post(window, std::move(pixels), false, true, false, true);
    };
    post(0);
    lifecycle.CollectPendingFrame();
    auto initial = fixture.app->NativeProcess().TakeLatestFrame();
    REQUIRE(initial);
    const auto before = lifecycle.State();
    const auto uptime = fixture.context->uptime_nanos.load();
    const auto generation = [&] {
        std::scoped_lock lock(fixture.context->egl.pace_mutex);
        return fixture.context->egl.pace_generation;
    };
    const auto swaps = generation();
    std::uint64_t now{}, sequence = initial->sequence;
    std::vector<int> colors;
    frontend::PresentCappedFramesUntil(
        16'666'667, 5'000'000, [&] { return now; },
        [&] {
            lifecycle.CollectPendingFrame();
            if (auto frame = fixture.app->NativeProcess().TakeLatestFrame()) {
                CHECK(frame->sequence == ++sequence);
                colors.push_back(frame->Pixels()[0]);
                CHECK(now == (colors.size() == 1 ? 1'000'000 : 3'000'000));
            }
        },
        [] { return true; },
        [&](std::uint64_t ns) {
            now += ns;
            if (now == 1'000'000) post(31);
            if (now == 3'000'000) post(79);
        });
    CHECK(colors == std::vector<int>{31, 79});
    CHECK(now == 5'000'000);
    CHECK(lifecycle.State().frame == before.frame);
    CHECK(lifecycle.State().clock_ticks == before.clock_ticks);
    CHECK(fixture.context->uptime_nanos.load() == uptime);
    CHECK(generation() == swaps);
    CHECK_FALSE(fixture.app->NativeProcess().TakeLatestFrame());
    system.Remove(window);
}

TEST_CASE("P3 ROM GLSurfaceView publishes beneath software overlays and retains EGL context") {
    // Realtime sessions publish window swaps through the fenced asynchronous readback; surface
    // destruction retires the pipeline and the recreated surface publishes again.
    for (const bool realtime : {false, true}) {
        INFO("realtime=" << realtime);
        RomWindowApp fixture("GlActivity", realtime);
        const auto await_gl_pixels = [&] {
            for (unsigned i = 0; i < 60; ++i) {
                fixture.Step();
                if (fixture.image && fixture.Pixel(60, 60)[1] >= 150) break;
                hal::SleepPreciseNs(1'000'000);
            }
            CHECK(fixture.Pixel(12, 12) == std::array{255, 0, 0, 255});
            CHECK(fixture.Pixel(60, 60)[1] >= 150);
        };
        await_gl_pixels();
        REQUIRE(fixture.Read("GlActivity", "contexts") == 1);
        CHECK(fixture.Read("GlActivity", "surfaceCreates") == 1);
        static_cast<void>(fixture.app->ActivityLifecycle().Suspend());
        CHECK(fixture.Read("GlActivity", "surfaceDestroys") == 1);
        CHECK(fixture.Read("GlActivity", "validOnDestroy") == 1);
        static_cast<void>(fixture.app->ActivityLifecycle().Resume());
        fixture.Step(10);
        CHECK(fixture.Read("GlActivity", "contexts") == 1);
        CHECK(fixture.Read("GlActivity", "surfaceCreates") == 2);
        fixture.image.reset();
        await_gl_pixels();
    }
}

TEST_CASE("P3 ROM VideoView delivers a decoded frame to its ROM Surface") {
    if (!ogplay::video::FfmpegAvailable()) return;
    RomWindowApp fixture("VideoActivity");
    bool video_frame{};
    for (unsigned i = 0; i < 90; ++i) {
        fixture.Step();
        if (fixture.image && fixture.Pixel(160, 80) != std::array{0, 0, 0, 255}) {
            video_frame = true;
            break;
        }
        hal::SleepPreciseNs(1'000'000);
    }
    if (!video_frame) {
        const auto info = TrySnapshotAndroidVideo(*fixture.context);
        MESSAGE("video windows=" << fixture.Windows() << " players=" << (info ? info->size() : 0)
                                 << " prepared=" << fixture.Read("VideoActivity", "prepared")
                                 << " error=" << fixture.Read("VideoActivity", "error"));
        for (const auto& record : fixture.logger.Snapshot(base::LogLevel::warn))
            MESSAGE(record.category << " " << record.message);
    }
    CHECK(video_frame);
}

TEST_CASE("P3 WebView reports a network load error while attached to a ROM window") {
    RomWindowApp fixture("WebActivity", false, false);
    fixture.Step(2);
    CHECK(fixture.Read("WebActivity", "networkErrors") == 1);
    CHECK(fixture.Windows() == 1);
    REQUIRE(fixture.image);
    CHECK(fixture.Pixel(100, 100) == std::array{48, 64, 80, 255});
    const auto warnings = fixture.ledger.Warnings();
    CHECK(std::ranges::any_of(warnings, [](const auto& warning) {
        return warning.id == std::string(base::kUiDegradedWarningPrefix) + "TextureView.hardwareAcceleration";
    }));
}

TEST_CASE("P3 orientation relaunch saves state and replaces the window at the new size") {
    RomWindowApp fixture("ConfigActivity");
    fixture.Step(2);
    fixture.Click(100, 100);
    fixture.Step(3);
    CHECK(fixture.Read("ConfigActivity", "creates") == 2);
    CHECK(fixture.Read("ConfigActivity", "changes") == 0);
    CHECK(fixture.Read("ConfigActivity", "restored") == 73);
    CHECK(fixture.Read("ConfigActivity", "order") == 45671283);
    CHECK(fixture.Read("ConfigActivity", "width") == 400);
    CHECK(fixture.Read("ConfigActivity", "height") == 320);
    CHECK(fixture.Read("ConfigActivity", "metricWidth") == 400);
    CHECK(fixture.Read("ConfigActivity", "orientation") == 2);
    REQUIRE(fixture.image);
    CHECK(fixture.image->width == 400);
    CHECK(fixture.image->height == 320);
    CHECK(fixture.Windows() == 1);
    CHECK(fixture.Pixel(100, 100) == std::array{32, 160, 64, 255});
    CHECK(fixture.Pixel(399, 319) == std::array{32, 160, 64, 255});
}

TEST_CASE("P3 handled orientation dispatches configuration and relayout without recreation") {
    RomWindowApp fixture("HandledConfigActivity");
    fixture.Step(2);
    fixture.Click(100, 100);
    fixture.Step(3);
    CHECK(fixture.Read("ConfigActivity", "creates") == 1);
    CHECK(fixture.Read("ConfigActivity", "changes") == 1);
    CHECK(fixture.Read("ConfigActivity", "order") == 0);
    CHECK(fixture.Read("ConfigActivity", "width") == 400);
    CHECK(fixture.Read("ConfigActivity", "height") == 320);
    CHECK(fixture.Read("ConfigActivity", "metricWidth") == 400);
    CHECK(fixture.Read("ConfigActivity", "orientation") == 2);
    REQUIRE(fixture.image);
    CHECK(fixture.image->width == 400);
    CHECK(fixture.Pixel(399, 319) == std::array{32, 160, 64, 255});
    CHECK(fixture.Windows() == 1);
}

TEST_CASE("P3 orientation rotation starts from a fixed portrait-natural phone model") {
    for (const int orientation : {0, 1}) {
        INFO("Manifest orientation=" << orientation);
        RomWindowApp fixture("ConfigActivity", false, true, orientation, orientation == 0 ? 400 : 320,
                             orientation == 0 ? 320 : 400);
        CHECK(fixture.Read("ConfigActivity", "initialDisplayRotation") == (orientation == 0 ? 1 : 0));
        CHECK(fixture.Read("ConfigActivity", "initialWindowRotation") == (orientation == 0 ? 1 : 0));
        fixture.Step(2);
        CHECK(fixture.Read("ConfigActivity", "notifications") == 0);
    }
    // Other requests preserve the logical shape, including a square display.
    for (const int orientation : {-1, 2, 4, 5, 10, 3, 13, 14}) {
        CHECK(GuestDisplayRotation(400, 320, orientation) == 1);
        CHECK(GuestDisplayRotation(320, 400, orientation) == 0);
        CHECK(GuestDisplayRotation(320, 320, orientation) == 0);
    }
    for (const auto& [orientation, rotation] :
         {std::pair{0, 1}, {6, 1}, {11, 1}, {8, 3}, {1, 0}, {7, 0}, {12, 0}, {9, 2}})
        CHECK(GuestDisplayRotation(320, 320, orientation) == rotation);
}

TEST_CASE("P3 orientation rotation watchers see display updates before configuration changes") {
    RomWindowApp fixture("HandledConfigActivity", false, true, 0, 400, 320);
    fixture.Step(2);
    fixture.Command(0, 1);
    CHECK(fixture.Read("ConfigActivity", "watchRotation") == 1);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 0);
    fixture.Command(0, 4);  // Collect on the guest main thread while only the session holds the watcher.
    fixture.Command(1);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 1);
    CHECK(fixture.Read("ConfigActivity", "notifiedRotation") == 0);
    CHECK(fixture.Read("ConfigActivity", "callbackDisplayRotation") == 0);
    CHECK(fixture.Read("ConfigActivity", "callbackChanges") == 0);
    CHECK(fixture.Read("ConfigActivity", "callbackCreates") == 1);
    CHECK(fixture.Read("ConfigActivity", "displayRotation") == 0);
    CHECK(fixture.Read("ConfigActivity", "windowRotation") == 0);
    CHECK(fixture.Read("ConfigActivity", "changes") == 1);
    CHECK(fixture.Read("ConfigActivity", "creates") == 1);
    CHECK(fixture.Read("ConfigActivity", "width") == 320);
    CHECK(fixture.Read("ConfigActivity", "height") == 400);
    CHECK(fixture.Read("ConfigActivity", "metricWidth") == 320);
    CHECK(fixture.Read("ConfigActivity", "orientation") == 1);
    fixture.Command(1);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 1);
}

TEST_CASE("P3 orientation 180 degree flips only invalidate display and notify registered binders") {
    RomWindowApp fixture("ConfigActivity", false, true, 0, 400, 320);
    fixture.Step(2);
    fixture.Command(0, 1);
    fixture.Command(8);
    fixture.Command(8, 3);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 1);
    CHECK(fixture.Read("ConfigActivity", "notifiedRotation") == 3);
    CHECK(fixture.Read("ConfigActivity", "callbackDisplayRotation") == 3);
    CHECK(fixture.Read("ConfigActivity", "displayRotation") == 3);
    CHECK(fixture.Read("ConfigActivity", "windowRotation") == 3);
    CHECK(fixture.Read("ConfigActivity", "changes") == 0);
    CHECK(fixture.Read("ConfigActivity", "creates") == 1);
    CHECK(fixture.Read("ConfigActivity", "order") == 0);
    CHECK(fixture.Read("ConfigActivity", "width") == 400);
    CHECK(fixture.Read("ConfigActivity", "height") == 320);
    CHECK(fixture.Read("ConfigActivity", "metricWidth") == 400);
    CHECK(fixture.Windows() == 1);
    fixture.Command(8);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 1);
    fixture.Command(8, 1);  // AOSP allows duplicate registrations.
    CHECK(fixture.Read("ConfigActivity", "watchRotation") == 3);
    fixture.Command(0);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 3);
    fixture.Command(0, 2);
    fixture.Command(8);
    CHECK(fixture.Read("ConfigActivity", "notifications") == 3);
    fixture.Command(8, 3);  // Read the cached Display again after unregistering.
    CHECK(fixture.Read("ConfigActivity", "displayRotation") == 3);
}

TEST_CASE("P3 continuous EGL producer completes one swap per Clock advance") {
    for (const bool realtime : {false, true}) {
        INFO("realtime=" << realtime);
        RomWindowApp fixture("GlActivity", realtime);
        for (unsigned i = 0; i < 30 && fixture.Read("GlActivity", "draws") < 3; ++i) {
            fixture.Step();
            hal::SleepPreciseNs(1'000'000);
        }
        REQUIRE(fixture.Read("GlActivity", "draws") >= 3);
        const auto settle = [&] {
            const auto deadline = hal::Clock::SteadyTimestampNs() + 2'000'000'000;
            while (!EglProducersSettled(*fixture.context))
                REQUIRE(hal::Clock::SteadyTimestampNs() < deadline);
        };
        settle();
        for (unsigned i = 0; i < 5; ++i) {
            const auto before = fixture.Read("GlActivity", "draws");
            const auto time = fixture.context->UptimeMillis();
            const auto nanos = fixture.context->uptime_nanos.load();
            if (realtime) CHECK(fixture.app->ActivityLifecycle().ReadyForFrame());
            fixture.Step();
            settle();
            CHECK(fixture.Read("GlActivity", "draws") == before + 1);
            CHECK(fixture.context->UptimeMillis() == time + 16);
            CHECK(fixture.context->uptime_nanos.load() - nanos == (realtime ? 16'000'001 : 16'000'000));
        }
    }
}

TEST_CASE("P3 dirty EGL producer without requestRender does not hold the Clock") {
    for (const bool realtime : {false, true}) {
        INFO("realtime=" << realtime);
        RomWindowApp fixture("DirtyGlActivity", realtime);
        for (unsigned i = 0; i < 30; ++i) {
            fixture.Step();
            hal::SleepPreciseNs(1'000'000);
            if (fixture.image && fixture.Pixel(60, 60)[1] >= 150) break;
        }
        fixture.Step(5);
        const auto before = fixture.Read("GlActivity", "draws");
        const auto time = fixture.context->UptimeMillis();
        if (realtime) CHECK(fixture.app->ActivityLifecycle().ReadyForFrame());
        fixture.Step(5);
        CHECK(fixture.Read("GlActivity", "draws") == before);
        CHECK(fixture.context->UptimeMillis() == time + 80);
    }
}

TEST_CASE("P3 slow EGL producer releases the Clock until it swaps again") {
    for (const bool realtime : {false, true}) {
        INFO("realtime=" << realtime);
        RomWindowApp fixture("GlActivity", realtime);
        auto& lifecycle = fixture.app->ActivityLifecycle();
        const auto settle = [&] {
            auto& egl = fixture.context->egl;
            const auto swapped = [&] {
                std::scoped_lock lock(egl.pace_mutex);
                return std::ranges::any_of(egl.producers, [](const auto& item) { return item.second.waiting; });
            };
            const auto deadline = hal::Clock::SteadyTimestampNs() + 2'000'000'000;
            while (!swapped()) {
                REQUIRE(hal::Clock::SteadyTimestampNs() < deadline);
                hal::SleepPreciseNs(1'000'000);
            }
        };
        for (unsigned i = 0; i < 30 && fixture.Read("GlActivity", "draws") < 3; ++i) {
            fixture.Step();
            hal::SleepPreciseNs(1'000'000);
        }
        REQUIRE(fixture.Read("GlActivity", "draws") >= 3);
        settle();
        const auto hold_draw = [&](bool hold) {
            auto& vm = fixture.app->DexVm().Vm();
            const dexvm::VmExecutionLockScope lock(vm.ExecutionLock());
            vm.SetStaticFieldBits("Lorg/ogplay/fixture/window/GlActivity;", "holdDraw", "I", hold);
        };
        constexpr std::uint64_t budget_ns = 30'000'000;
        lifecycle.SetEglProducerWaitBudgetForTesting(budget_ns);
        hold_draw(true);
        if (realtime) hal::SleepPreciseNs(fixture.context->frame_period_ns);
        const auto ticks = fixture.context->UptimeMillis();
        fixture.Step();
        const auto deadline = hal::Clock::SteadyTimestampNs() + 2'000'000'000;
        while (!fixture.Read("GlActivity", "slowDraws"))
            REQUIRE(hal::Clock::SteadyTimestampNs() < deadline);
        if (realtime) {
            // The held producer may poll native time; realtime uptime keeps following host
            // time while the step waits.
            fixture.host_ns += 16'000'001;
            CHECK_FALSE(lifecycle.ReadyForFrame(true));
            CHECK(fixture.context->UptimeMillis() == ticks + 32);
            hal::SleepPreciseNs(budget_ns);
            fixture.host_ns += 16'000'001;
            CHECK(lifecycle.ReadyForFrame(true));
        }
        const auto draws = fixture.Read("GlActivity", "draws");
        fixture.Step(2);
        CHECK(fixture.context->UptimeMillis() == ticks + (realtime ? 80 : 48));
        CHECK(fixture.Read("GlActivity", "draws") == draws);
        const auto warnings = fixture.logger.Snapshot(base::LogLevel::warn, "runtime.egl.pacing");
        CHECK(warnings.size() == 1);
        hold_draw(false);
        settle();
        if (realtime) hal::SleepPreciseNs(fixture.context->frame_period_ns);
        fixture.Step();
        settle();
        CHECK(fixture.Read("GlActivity", "draws") == draws + 2);
    }
}
