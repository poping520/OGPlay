#include "android_value_fixture.h"
#include "interpreter_backends.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("WebView host engine renders local HTML, scripts, storage, XHR and link input") {
    auto available = ogplay::hal::CreateWebContent(false);
    if (!available) {
        MESSAGE("System WebView unavailable; NoWebEngine is covered by configuration tests");
        return;
    }
    available.reset();
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::vector<std::string> events;
        std::string result;
        auto client = IntrinsicClassBuilder::Class("Ltest/HostWebClient;", "Landroid/webkit/WebViewClient;");
        client.VirtualMethod("onPageStarted", "(Landroid/webkit/WebView;Ljava/lang/String;Landroid/graphics/Bitmap;)V",
                             [&](IntrinsicContext&) {
                                 events.emplace_back("start");
                                 return VmValue::Void();
                             });
        client.VirtualMethod("onPageFinished", "(Landroid/webkit/WebView;Ljava/lang/String;)V", [&](IntrinsicContext&) {
            events.emplace_back("finish");
            return VmValue::Void();
        });
        client.VirtualMethod("onReceivedError", "(Landroid/webkit/WebView;ILjava/lang/String;Ljava/lang/String;)V",
                             [&](IntrinsicContext& c) {
                                 events.push_back("error:" + std::to_string(c.arguments[1].AsInt()));
                                 return VmValue::Void();
                             });
        client.VirtualMethod("shouldOverrideUrlLoading", "(Landroid/webkit/WebView;Ljava/lang/String;)Z",
                             [&](IntrinsicContext& c) {
                                 events.push_back(c.vm.StringUtf8(c.arguments[1].ref));
                                 return VmValue::Int(1);
                             });
        auto callback = IntrinsicClassBuilder::Class("Ltest/HostWebResult;", "Ljava/lang/Object;",
                                                     {"Landroid/webkit/ValueCallback;"});
        callback.VirtualMethod("onReceiveValue", "(Ljava/lang/Object;)V", [&](IntrinsicContext& c) {
            result = c.vm.StringUtf8(c.arguments[0].ref);
            return VmValue::Void();
        });
        AndroidValueVm f(backend, {std::move(client).Build(), std::move(callback).Build()});
        PrepareAndroidMainLooper(f.vm, f.context);
        const auto data = [](std::string_view s) {
            const auto bytes = std::as_bytes(std::span{s});
            return std::vector<std::byte>(bytes.begin(), bytes.end());
        };
        const std::array entries{
            VfsMountEntry{
                "index.html",
                data(
                    "<html><head><title>Host fixture</title><script src='relative.js'></script></head><body style='margin:0;background:#2468ac'><a style='display:block;width:100px;height:100px;background:#c02040' href='game:exit'>Exit</a><script>localStorage.setItem('key','stored');var xhrResult='';var x=new XMLHttpRequest();x.open('GET','value.txt');x.onload=()=>xhrResult=x.responseText;x.send()</script></body></html>")},
            VfsMountEntry{"relative.js", data("var relativeResult=37;")},
            VfsMountEntry{"value.txt", data("local xhr")}};
        f.context->vfs->Mount(VfsSource::apk, "/webview-host", entries);
        const auto activity = f.New("Landroid/app/Activity;");
        const auto view = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        const auto settings = f.On(view, "getSettings", "()Landroid/webkit/WebSettings;").ref;
        const auto listener = f.vm.NewIntrinsicInstance("Ltest/HostWebClient;");
        const auto receiver = f.vm.NewIntrinsicInstance("Ltest/HostWebResult;");
        const auto roots = f.vm.ProtectReferences(std::array{view, activity, receiver, listener});
        const auto str = [&](std::string_view s) { return VmValue::Ref(f.vm.NewStringUtf8(s)); };
        f.On(view, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        f.On(settings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
        f.On(settings, "setDomStorageEnabled", "(Z)V", {VmValue::Int(1)});
        f.On(view, "layout", "(IIII)V", {VmValue::Int(0), VmValue::Int(0), VmValue::Int(320), VmValue::Int(180)});
        const auto pump = [&](const auto& predicate) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            do {
                ogplay::hal::PumpWebContentEvents();
                f.context->uptime_nanos.fetch_add(20'000'000);
                auto error = DispatchFixtureMessages(f.vm, *f.context);
                REQUIRE_MESSAGE(!error, error.value_or(""));
                if (predicate()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        };
        f.On(view, "loadUrl", "(Ljava/lang/String;)V", {str("file:///webview-host/index.html")});
        REQUIRE(pump([&] { return std::ranges::find(events, "finish") != events.end(); }));
        CHECK(events == std::vector<std::string>{"start", "finish"});
        const auto evaluate = [&](std::string_view script) {
            result.clear();
            f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
                 {str(script), VmValue::Ref(receiver)});
            REQUIRE(pump([&] { return !result.empty(); }));
            return result;
        };
        REQUIRE(pump([&] { return evaluate("xhrResult") == "\"local xhr\""; }));
        CHECK(evaluate("[relativeResult,xhrResult,localStorage.getItem('key')]") == "[37,\"local xhr\",\"stored\"]");
        CHECK(evaluate("'hello'") == "\"hello\"");
        CHECK(evaluate("undefined") == "null");
        CHECK(evaluate("({answer:42})") == "{\"answer\":42}");
        CHECK(evaluate("innerWidth*devicePixelRatio") == "320");
        const auto bitmap =
            f.Static("Landroid/graphics/Bitmap;", "createBitmap",
                     "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;",
                     {VmValue::Int(320), VmValue::Int(180),
                      f.Static("Landroid/graphics/Bitmap$Config;", "valueOf",
                               "(Ljava/lang/String;)Landroid/graphics/Bitmap$Config;", {str("ARGB_8888")})})
                .ref;
        const auto canvas = f.New("Landroid/graphics/Canvas;", "(Landroid/graphics/Bitmap;)V", {VmValue::Ref(bitmap)});
        CHECK(pump([&] {
            f.On(view, "draw", "(Landroid/graphics/Canvas;)V", {VmValue::Ref(canvas)});
            return static_cast<std::uint32_t>(
                       f.On(bitmap, "getPixel", "(II)I", {VmValue::Int(300), VmValue::Int(170)}).AsInt()) ==
                   0xff2468acU;
        }));
        const auto fieldRef = [&](VmObjectRef object, const char* name, const char* descriptor) {
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, descriptor);
            REQUIRE(field);
            return VmObjectRef{f.model.InstanceSlots(object)[f.linker.Field(*field).slot].bits};
        };
        const auto provider = fieldRef(view, "mProvider", "Landroid/webkit/WebViewProvider;");
        const auto engine = fieldRef(provider, "engine", "Lorg/ogplay/webview/WebEngine;");
        const auto pixels = fieldRef(engine, "pixels", "[I");
        REQUIRE(pixels.IsValid());
        evaluate("document.body.style.background='#345678'");
        REQUIRE(pump([&] {
            f.On(view, "draw", "(Landroid/graphics/Canvas;)V", {VmValue::Ref(canvas)});
            return static_cast<std::uint32_t>(
                       f.On(bitmap, "getPixel", "(II)I", {VmValue::Int(300), VmValue::Int(170)}).AsInt()) ==
                   0xff345678U;
        }));
        CHECK(fieldRef(engine, "pixels", "[I") == pixels);
        // A real pointer pair must hit WebKit's anchor and return through the guest client.
        for (int action : {0, 1}) {
            const auto event = f.Static("Landroid/view/MotionEvent;", "obtain", "(JJIFFI)Landroid/view/MotionEvent;",
                                        {VmValue::Long(0), VmValue::Long(0), VmValue::Int(action), VmValue::Float(40),
                                         VmValue::Float(40), VmValue::Int(0)})
                                   .ref;
            f.On(view, "onTouchEvent", "(Landroid/view/MotionEvent;)Z", {VmValue::Ref(event)});
            REQUIRE(pump([] { return true; }));
        }
        CHECK(pump([&] { return std::ranges::find(events, "game:exit") != events.end(); }));
        CHECK(evaluate("localStorage.key(0)") == "\"key\"");
        CHECK(f.vm.StringUtf8(f.On(view, "getTitle", "()Ljava/lang/String;").ref) == "Host fixture");
        const auto bundle = f.New("Landroid/os/Bundle;");
        CHECK(
            f.On(view, "saveState", "(Landroid/os/Bundle;)Landroid/webkit/WebBackForwardList;", {VmValue::Ref(bundle)})
                .ref.IsValid());
        const auto second = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        const auto secondRoots = f.vm.ProtectReferences(std::array{second});
        f.On(second, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        const auto secondSettings = f.On(second, "getSettings", "()Landroid/webkit/WebSettings;").ref;
        f.On(secondSettings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
        events.clear();
        CHECK(f.On(second, "restoreState", "(Landroid/os/Bundle;)Landroid/webkit/WebBackForwardList;",
                   {VmValue::Ref(bundle)})
                  .ref.IsValid());
        REQUIRE(pump([&] { return std::ranges::find(events, "finish") != events.end(); }));
        CHECK(f.vm.StringUtf8(f.On(second, "getTitle", "()Ljava/lang/String;").ref) == "Host fixture");
        f.On(second, "destroy", "()V");
        CHECK(evaluate("relativeResult") == "37");
        events.clear();
        f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
             {str("localStorage.setItem('race','injected')"), VmValue::Ref(VmObjectRef{})});
        f.On(view, "reload", "()V");
        REQUIRE(pump([&] { return std::ranges::find(events, "finish") != events.end(); }));
        CHECK(evaluate("localStorage.getItem('key')") == "\"stored\"");
        CHECK(evaluate("localStorage.getItem('race')") == "\"injected\"");
        events.clear();
        f.On(view, "loadDataWithBaseURL",
             "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
             {str("https://fixture.invalid/base/"),
              str("<html><title>Inline fixture</title><body style='background:#123456'>inline</body></html>"),
              str("text/html"), str("UTF-8"), str("https://fixture.invalid/history")});
        REQUIRE(pump([&] { return std::ranges::find(events, "finish") != events.end(); }));
        CHECK(evaluate("document.body.textContent") == "\"inline\"");
        CHECK(f.vm.StringUtf8(f.On(view, "getUrl", "()Ljava/lang/String;").ref) == "https://fixture.invalid/history");
        CHECK(f.On(view, "canGoBack", "()Z").AsInt() == 1);
        events.clear();
        f.On(view, "goBack", "()V");
        REQUIRE(pump([&] { return std::ranges::find(events, "finish") != events.end(); }));
        CHECK(evaluate("relativeResult") == "37");
        events.clear();
        f.On(view, "loadUrl", "(Ljava/lang/String;)V", {str("https://offline.invalid/")});
        REQUIRE(pump([&] { return std::ranges::find(events, "finish") != events.end(); }));
        CHECK(events == std::vector<std::string>{"start", "error:-2", "finish"});
        // GC can retire a peer's native owner before the engine finalizer runs.
        // A finalizer must clear Java references, without recycling that peer again.
        const auto pageBitmap = fieldRef(engine, "bitmap", "Landroid/graphics/Bitmap;");
        REQUIRE(pageBitmap.IsValid());
        const auto nativeBitmap = f.linker.FindFieldRecursive(f.model.ObjectClass(pageBitmap), "mNativeBitmap", "I");
        REQUIRE(nativeBitmap);
        const auto token = f.model.InstanceSlots(pageBitmap)[f.linker.Field(*nativeBitmap).slot].bits;
        f.Static("Landroid/graphics/Bitmap;", "nativeDestructor", "(I)V",
                 {VmValue::Int(static_cast<std::int32_t>(token))});
        CHECK_FALSE(f.OnOutcome(engine, "finalize", "()V").exception.IsValid());
        f.On(view, "destroy", "()V");
    }
}

TEST_CASE("WebView host records unsupported transparent snapshot backgrounds") {
    auto web = ogplay::hal::CreateWebContent(false);
    if (!web) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
    web->Configure(160, 90, 1, true, true, "OGPlay test", "");
    web->Background(0);
    const std::string html =
        "<html style='background:transparent'><body style='margin:0;background:transparent'><div style='width:20px;height:20px;background:red'></div></body></html>";
    const auto bytes = std::as_bytes(std::span{html});
    web->LoadData("https://alpha.fixture/", {bytes.begin(), bytes.end()}, "text/html", "UTF-8");
    bool finished = false, degraded = false;
    std::optional<ogplay::hal::WebContentFrame> frame;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        ogplay::hal::PumpWebContentEvents();
        while (auto event = web->Poll()) {
            if (event->type == "finished") finished = true;
            if (event->type == "degraded") degraded = true;
        }
        if (auto next = web->TakeFrame()) frame = std::move(next);
        if (finished && frame && frame->argb[0] == 0xffff0000U) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    REQUIRE(finished);
    REQUIRE(frame.has_value());
    CHECK(frame->argb[0] == 0xffff0000U);
#if defined(_WIN32)
    CHECK_FALSE(degraded);
    CHECK((frame->argb.back() >> 24U) == 0);  // WGC preserves the transparent composition visual.
#else
    CHECK(degraded);
    CHECK((frame->argb.back() >> 24U) == 255);  // Public WK snapshot API flattens the page background.
#endif
}

#if defined(_WIN32)
TEST_CASE("WebView Windows WGC preserves alpha density visibility and idle capture") {
    auto web = ogplay::hal::CreateWebContent(false);
    if (!web) {
        MESSAGE("WebView2 Runtime or interactive capture session unavailable");
        return;
    }
    std::atomic<unsigned> wakes{};
    web->SetEventWake([&] { ++wakes; });
    web->Configure(1280, 720, 2, true, true, "OGPlay capture test", "");
    web->Background(0);
    const std::string html =
        "<body style='margin:0;background:transparent'><div style='width:30px;height:30px;background:rgba(200,100,50,.5)'></div></body>";
    const auto bytes = std::as_bytes(std::span{html});
    web->LoadData("https://capture.fixture/", {bytes.begin(), bytes.end()}, "text/html", "UTF-8");
    std::optional<ogplay::hal::WebContentFrame> frame;
    std::string script;
    const auto pump = [&](const auto& predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        do {
            ogplay::hal::PumpWebContentEvents();
            while (auto event = web->Poll())
                if (event->type == "script") script = event->value;
            if (auto next = web->TakeFrame()) {
                if (frame) web->RecycleFrame(std::move(*frame));
                frame = std::move(next);
            }
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    REQUIRE(pump([&] {
        return frame && frame->width == 1280 && frame->height == 720 && (frame->argb[10 * 1280 + 10] >> 24U) == 128;
    }));
    const auto pixel = frame->argb[10 * 1280 + 10];
    CHECK(((pixel >> 16U) & 255U) >= 198U);
    CHECK(((pixel >> 16U) & 255U) <= 201U);
    CHECK(((pixel >> 8U) & 255U) >= 98U);
    CHECK(((pixel >> 8U) & 255U) <= 101U);
    CHECK((pixel & 255U) >= 48U);
    CHECK((pixel & 255U) <= 51U);
    CHECK(frame->argb.back() == 0);
    web->Script("[devicePixelRatio,innerWidth,innerHeight]", "density");
    REQUIRE(pump([&] { return script == "[2,640,360]"; }));
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    REQUIRE(pump([&] { return std::chrono::steady_clock::now() >= until; }));
    const auto idle_wakes = wakes.load();
    until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    REQUIRE(pump([&] { return std::chrono::steady_clock::now() >= until; }));
    CHECK(wakes == idle_wakes);
    web->Configure(640, 360, 2, false, true, "OGPlay capture test", "");
    web->Script("document.body.style.background='#123456'", "hidden");
    REQUIRE(pump([&] { return script == "\"#123456\""; }));
    if (frame) {
        web->RecycleFrame(std::move(*frame));
        frame.reset();
    }
    until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    REQUIRE(pump([&] { return std::chrono::steady_clock::now() >= until; }));
    CHECK_FALSE(frame);
    web->Configure(640, 360, 2, true, true, "OGPlay capture test", "");
    REQUIRE(
        pump([&] { return frame && frame->width == 640 && frame->height == 360 && frame->argb.back() == 0xff123456; }));
    web->SetEventWake({});
}
#endif
