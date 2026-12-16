#include "android_value_fixture.h"
#include "interpreter_backends.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <thread>

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

TEST_CASE("WebView interaction bridge, dialogs, IO thread, touch, find and editor") {
    if (!ogplay::hal::CreateWebContent(false)) {
        MESSAGE("System WebView or WindowServer unavailable; skipping host interaction");
        return;
    }
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        std::string result;
        bool finished = false, popup_finished = false;
        VmObjectRef popup;
        AndroidValueVm* fixture = nullptr;
        std::uint64_t bridge_thread{}, io_thread{}, resource_thread{};
        int dialogs{}, matches = -1;
        auto callback = IntrinsicClassBuilder::Class("Ltest/WebInteractionResult;", "Ljava/lang/Object;",
                                                     {"Landroid/webkit/ValueCallback;"});
        callback.VirtualMethod("onReceiveValue", "(Ljava/lang/Object;)V", [&](IntrinsicContext& c) {
            result = c.vm.StringUtf8(c.arguments[0].ref);
            return VmValue::Void();
        });
        auto bridge = IntrinsicClassBuilder::Class("Ltest/WebInteractionBridge;");
        bridge.VirtualMethod("add", "(IJD)D", [&](IntrinsicContext& c) {
            bridge_thread = c.vm.CurrentContextToken();
            return VmValue::Double(c.arguments[0].AsInt() + static_cast<double>(c.arguments[1].AsLong()) +
                                   c.arguments[2].AsDouble());
        });
        bridge.VirtualMethod("echo", "(Ljava/lang/String;)Ljava/lang/String;",
                             [](IntrinsicContext& c) { return c.arguments[0]; });
        bridge.VirtualMethod("fail", "()V", [](IntrinsicContext&) -> VmValue {
            throw VmJavaThrow{"Ljava/lang/IllegalStateException;", "bridge fixture"};
        });
        auto client = IntrinsicClassBuilder::Class("Ltest/WebInteractionClient;", "Landroid/webkit/WebViewClient;");
        client.VirtualMethod("onPageFinished", "(Landroid/webkit/WebView;Ljava/lang/String;)V",
                             [&](IntrinsicContext& c) {
                                 if (c.arguments[0].ref == popup)
                                     popup_finished = true;
                                 else
                                     finished = true;
                                 return VmValue::Void();
                             });
        client.VirtualMethod("shouldInterceptRequest",
                             "(Landroid/webkit/WebView;Ljava/lang/String;)Landroid/webkit/WebResourceResponse;",
                             [&](IntrinsicContext& c) {
                                 io_thread = c.vm.CurrentContextToken();
                                 return VmValue::Ref(VmObjectRef{});
                             });
        client.VirtualMethod("onLoadResource", "(Landroid/webkit/WebView;Ljava/lang/String;)V",
                             [&](IntrinsicContext& c) {
                                 resource_thread = c.vm.CurrentContextToken();
                                 return VmValue::Void();
                             });
        auto chrome = IntrinsicClassBuilder::Class("Ltest/WebInteractionChrome;", "Landroid/webkit/WebChromeClient;");
        chrome.VirtualMethod(
            "onJsPrompt",
            "(Landroid/webkit/WebView;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/webkit/JsPromptResult;)Z",
            [&](IntrinsicContext& c) {
                ++dialogs;
                const auto type = c.vm.Model().ObjectClass(c.arguments[4].ref);
                const auto method = c.vm.Linker().FindVtableIndex(type, "confirm", "(Ljava/lang/String;)V");
                REQUIRE(method);
                const auto outcome = c.vm.Call(
                    c.vm.Linker().Class(type).vtable[*method],
                    std::array{VmValue::Ref(c.arguments[4].ref), VmValue::Ref(c.vm.NewStringUtf8("guest reply"))});
                REQUIRE_FALSE(outcome.exception.IsValid());
                return VmValue::Int(1);
            });
        chrome.VirtualMethod("onGeolocationPermissionsShowPrompt",
                             "(Ljava/lang/String;Landroid/webkit/GeolocationPermissions$Callback;)V",
                             [&](IntrinsicContext& c) {
                                 fixture->On(c.arguments[1].ref, "invoke", "(Ljava/lang/String;ZZ)V",
                                             {c.arguments[0], VmValue::Int(1), VmValue::Int(1)});
                                 return VmValue::Void();
                             });
        chrome.VirtualMethod(
            "onCreateWindow", "(Landroid/webkit/WebView;ZZLandroid/os/Message;)Z", [&](IntrinsicContext& c) {
                const auto message = c.arguments[3].ref;
                const auto field =
                    c.vm.Linker().FindFieldRecursive(c.vm.Model().ObjectClass(message), "obj", "Ljava/lang/Object;");
                REQUIRE(field);
                const auto transport =
                    VmObjectRef{c.vm.Model().InstanceSlots(message)[c.vm.Linker().Field(*field).slot].bits};
                fixture->On(transport, "setWebView", "(Landroid/webkit/WebView;)V", {VmValue::Ref(popup)});
                fixture->On(message, "sendToTarget", "()V");
                return VmValue::Int(1);
            });
        auto find = IntrinsicClassBuilder::Class("Ltest/WebInteractionFind;", "Ljava/lang/Object;",
                                                 {"Landroid/webkit/WebView$FindListener;"});
        find.VirtualMethod("onFindResultReceived", "(IIZ)V", [&](IntrinsicContext& c) {
            if (c.arguments[2].AsInt()) matches = c.arguments[1].AsInt();
            return VmValue::Void();
        });
        AndroidValueVm f(backend, {std::move(callback).Build(), std::move(bridge).Build(), std::move(client).Build(),
                                   std::move(chrome).Build(), std::move(find).Build()});
        fixture = &f;
        f.context->target_sdk_version = 16;
        PrepareAndroidMainLooper(f.vm, f.context);
        const auto activity = f.New("Landroid/app/Activity;");
        const auto view = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        popup = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        const auto settings = f.On(view, "getSettings", "()Landroid/webkit/WebSettings;").ref;
        const auto receiver = f.vm.NewIntrinsicInstance("Ltest/WebInteractionResult;");
        const auto object = f.vm.NewIntrinsicInstance("Ltest/WebInteractionBridge;");
        const auto listener = f.vm.NewIntrinsicInstance("Ltest/WebInteractionClient;");
        const auto chrome_client = f.vm.NewIntrinsicInstance("Ltest/WebInteractionChrome;");
        const auto find_listener = f.vm.NewIntrinsicInstance("Ltest/WebInteractionFind;");
        const auto roots = f.vm.ProtectReferences(
            std::array{activity, view, receiver, object, listener, chrome_client, find_listener, popup});
        const auto str = [&](std::string_view value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
        f.On(view, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        f.On(view, "setWebChromeClient", "(Landroid/webkit/WebChromeClient;)V", {VmValue::Ref(chrome_client)});
        f.On(settings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
        f.On(settings, "setDomStorageEnabled", "(Z)V", {VmValue::Int(1)});
        f.On(view, "layout", "(IIII)V", {VmValue::Int(0), VmValue::Int(0), VmValue::Int(320), VmValue::Int(180)});
        const auto pump = [&](const auto& predicate) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            do {
                ogplay::hal::PumpWebContentEvents();
                f.context->uptime_nanos.fetch_add(20'000'000);
                QueueAndroidDisplayFrame(f.vm.ExecutionLock(), *f.context);
                const auto error = DispatchFixtureMessages(f.vm, *f.context);
                REQUIRE_MESSAGE(!error, error.value_or(""));
                if (predicate()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        };
        const auto evaluate = [&](std::string_view script) {
            result.clear();
            f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
                 {str(script), VmValue::Ref(receiver)});
            REQUIRE(pump([&] { return !result.empty(); }));
            return result;
        };
        const std::string html =
            "<body style='margin:0'><div id=s style='height:60px;overflow:auto'><div style='height:600px'>needle needle</div></div><input id=e><script>var touches=[];for(const t of ['touchstart','touchmove','touchend','touchcancel','click'])s.addEventListener(t,e=>{touches.push(t);if(window.prevent)e.preventDefault()})</script>";
        const auto bytes = std::as_bytes(std::span{html});
        f.context->vfs->Mount(
            VfsSource::apk, "/web-interaction",
            std::array{VfsMountEntry{"index.html", std::vector<std::byte>(bytes.begin(), bytes.end())}});
        f.On(view, "addJavascriptInterface", "(Ljava/lang/Object;Ljava/lang/String;)V",
             {VmValue::Ref(object), str("bridge")});
        f.On(view, "loadUrl", "(Ljava/lang/String;)V", {str("file:///web-interaction/index.html")});
        REQUIRE(pump([&] { return finished; }));
        CHECK(io_thread != 0);
        CHECK(io_thread != 1);
        CHECK(resource_thread == 1);
        CHECK(evaluate("bridge.add(2.9,3,4.5)") == "9.5");
        CHECK(bridge_thread != 0);
        CHECK(bridge_thread != 1);
        CHECK(bridge_thread != io_thread);
        CHECK(evaluate("[bridge.echo('hello'),bridge.echo(null),bridge.echo(undefined)]") ==
              "[\"hello\",null,\"undefined\"]");
        CHECK(evaluate(
                  "(()=>{try{bridge.fail();return false}catch(e){return e.message.includes('bridge fixture')}})()") ==
              "true");
        CHECK(evaluate("prompt('question','default')") == "\"guest reply\"");
        CHECK(dialogs == 1);
        f.On(view, "setWebChromeClient", "(Landroid/webkit/WebChromeClient;)V", {VmValue::Ref(VmObjectRef{})});
        result.clear();
        f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
             {str("alert('default ROM dialog');'dismissed'"), VmValue::Ref(receiver)});
        const auto windows =
            f.Static("Landroid/view/WindowManagerGlobal;", "getInstance", "()Landroid/view/WindowManagerGlobal;").ref;
        const auto viewsField =
            f.linker.FindFieldRecursive(f.model.ObjectClass(windows), "mViews", "Ljava/util/ArrayList;");
        REQUIRE(viewsField);
        const auto views = VmObjectRef{f.model.InstanceSlots(windows)[f.linker.Field(*viewsField).slot].bits};
        REQUIRE(pump([&] { return f.On(views, "size", "()I").AsInt() > 0; }));
        const auto decor =
            f.On(views, "get", "(I)Ljava/lang/Object;", {VmValue::Int(f.On(views, "size", "()I").AsInt() - 1)}).ref;
        const auto positive = f.On(decor, "findViewById", "(I)Landroid/view/View;", {VmValue::Int(16908313)}).ref;
        REQUIRE(positive.IsValid());
        CHECK(f.On(positive, "performClick", "()Z").AsInt() == 1);
        REQUIRE(pump([&] { return !result.empty(); }));
        CHECK(result == "\"dismissed\"");
        f.On(view, "setWebChromeClient", "(Landroid/webkit/WebChromeClient;)V", {VmValue::Ref(chrome_client)});

        f.On(view, "removeJavascriptInterface", "(Ljava/lang/String;)V", {str("bridge")});
        CHECK(evaluate("typeof bridge.add") == "\"function\"");
        const auto touch = [&](int action, float x, float y) {
            const auto event = f.Static("Landroid/view/MotionEvent;", "obtain", "(JJIFFI)Landroid/view/MotionEvent;",
                                        {VmValue::Long(0), VmValue::Long(0), VmValue::Int(action), VmValue::Float(x),
                                         VmValue::Float(y), VmValue::Int(0)})
                                   .ref;
            f.On(view, "onTouchEvent", "(Landroid/view/MotionEvent;)Z", {VmValue::Ref(event)});
        };
#if defined(_WIN32)
        CHECK(
            evaluate(
                "['ontouchstart' in window,'ontouchstart' in document,'ontouchstart' in HTMLElement.prototype,typeof __ogplayInput.touch]") ==
            "[true,true,true,\"undefined\"]");
        evaluate("window.settled=false;s.addEventListener('scrollend',()=>settled=true,{once:true})");
        evaluate(
            "window.trusted=true;for(const t of ['touchstart','touchmove','touchend','touchcancel','click'])s.addEventListener(t,e=>trusted&&=e.isTrusted)");
#endif
        touch(0, 50, 50);
        touch(2, 50, 20);
        touch(1, 50, 20);
        CHECK(evaluate("touches.slice(0,3)") == "[\"touchstart\",\"touchmove\",\"touchend\"]");
        REQUIRE(pump([&] { return evaluate("s.scrollTop>0") == "true"; }));
#if defined(_WIN32)
        // A tap during Chromium's native fling stops the fling. Exercise
        // independent jitter and drag gestures after the scroll has ended.
        REQUIRE(pump([&] { return evaluate("settled") == "true"; }));
        CHECK(evaluate("touches.includes('click')") == "false");
#endif
        // Movement within the API 19 touch slop from the down point is still a tap, as a mouse click with jitter.
        evaluate("s.scrollTop=0;touches=[]");
        touch(0, 50, 50);
        touch(2, 54, 53);
        touch(1, 54, 53);
        REQUIRE(pump([&] { return evaluate("touches.includes('click')") == "true"; }));
        CHECK(evaluate("s.scrollTop") == "0");
        CHECK(
            evaluate(
                "window.propertyTouch=0;document.ontouchstart=e=>{propertyTouch=e.touches.item(0).identifier+1};true") ==
            "true");
        touch(0, 50, 50);
        touch(3, 50, 50);
#if defined(_WIN32)
        REQUIRE(pump([&] { return evaluate("propertyTouch>0 && touches.at(-1)==='touchcancel'") == "true"; }));
        CHECK(evaluate("[trusted,touches.filter(t=>t==='click').length]") == "[true,1]");
#elif defined(__linux__) && !defined(__ANDROID__)
        CHECK(evaluate("propertyTouch>0 && touches.at(-1)==='touchcancel'") == "true");
#else
        CHECK(evaluate("propertyTouch") == "1");
#endif

        evaluate("s.scrollTop=0;touches=[];window.prevent=true");
        touch(0, 50, 50);
        touch(2, 50, 20);
        touch(1, 50, 20);
        CHECK(evaluate("[s.scrollTop,touches.includes('click')]") == "[0,false]");
        touch(0, 50, 50);
        touch(3, 50, 50);
        CHECK(evaluate("touches[touches.length-1]") == "\"touchcancel\"");
        touch(0, 20, 70);
        touch(3, 20, 70);
        evaluate("0");
        const auto hit = f.On(view, "getHitTestResult", "()Landroid/webkit/WebView$HitTestResult;").ref;
        CHECK(f.On(hit, "getType", "()I").AsInt() == 9);
        f.On(view, "setFindListener", "(Landroid/webkit/WebView$FindListener;)V", {VmValue::Ref(find_listener)});
        f.On(view, "findAllAsync", "(Ljava/lang/String;)V", {str("needle")});
        REQUIRE(pump([&] { return matches >= 0; }));
        CHECK(matches == 2);
        f.On(view, "clearMatches", "()V");
        CHECK(evaluate("document.querySelectorAll('mark').length") == "0");
        evaluate("e.focus()");
        const auto editor = f.New("Landroid/view/inputmethod/EditorInfo;");
        const auto connection =
            f.On(view, "onCreateInputConnection",
                 "(Landroid/view/inputmethod/EditorInfo;)Landroid/view/inputmethod/InputConnection;",
                 {VmValue::Ref(editor)})
                .ref;
        REQUIRE(connection.IsValid());
        f.On(connection, "commitText", "(Ljava/lang/CharSequence;I)Z", {str("hello"), VmValue::Int(1)});
        CHECK(evaluate("e.value") == "\"hello\"");
        f.On(connection, "deleteSurroundingText", "(II)Z", {VmValue::Int(2), VmValue::Int(0)});
        CHECK(evaluate("e.value") == "\"hel\"");
        f.On(connection, "setComposingText", "(Ljava/lang/CharSequence;I)Z", {str("a"), VmValue::Int(1)});
        f.On(connection, "setComposingText", "(Ljava/lang/CharSequence;I)Z", {str("ab"), VmValue::Int(1)});
        CHECK(evaluate("e.value") == "\"helab\"");
        f.On(connection, "commitText", "(Ljava/lang/CharSequence;I)Z", {str("Z"), VmValue::Int(1)});
        CHECK(evaluate("e.value") == "\"helZ\"");
        evaluate(
            "window.ce=document.createElement('div');ce.contentEditable='true';ce.textContent='ABCD';document.body.append(ce);ce.focus();window.compositions=[];for(const t of ['compositionstart','compositionupdate','compositionend'])ce.addEventListener(t,e=>compositions.push(e.type))");
        f.On(connection, "setSelection", "(II)Z", {VmValue::Int(1), VmValue::Int(3)});
        f.On(connection, "setComposingText", "(Ljava/lang/CharSequence;I)Z", {str("a"), VmValue::Int(1)});
        f.On(connection, "setComposingText", "(Ljava/lang/CharSequence;I)Z", {str("ab"), VmValue::Int(1)});
        CHECK(evaluate("ce.textContent") == "\"AabD\"");
        f.On(connection, "commitText", "(Ljava/lang/CharSequence;I)Z", {str("Z"), VmValue::Int(1)});
        CHECK(evaluate("[ce.textContent,compositions]") ==
              "[\"AZD\",[\"compositionstart\",\"compositionupdate\",\"compositionupdate\",\"compositionend\"]]");
        f.On(connection, "setSelection", "(II)Z", {VmValue::Int(1), VmValue::Int(2)});
        f.On(connection, "commitText", "(Ljava/lang/CharSequence;I)Z", {str("Q"), VmValue::Int(1)});
        CHECK(evaluate("ce.textContent") == "\"AQD\"");
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
        // Feed real two-contact ROM MotionEvents through the provider, including
        // a nonzero changed index and a change of order in the move sample.
        const auto pair = [&](int action, int time, int first, float x0, float x1) {
            constexpr auto type = "Landroid/view/MotionEvent$PointerCoords;";
            const auto ids = f.model.NewPrimitiveArray(f.linker.ResolveDescriptor("[I"), JniPrimitiveKind::integer, 2);
            const auto points = f.model.NewObjectArray(f.linker.ResolveDescriptor(std::string("[") + type),
                                                       f.linker.ResolveDescriptor(type), 2);
            const auto keep = f.vm.ProtectReferences(std::array{ids, points});
            for (int i = 0; i < 2; ++i) {
                f.model.SetPrimitiveElement(ids, i, i == first ? 0 : 7);
                const auto point = f.New(type);
                for (auto [field, value] :
                     {std::pair{"x", i == 0 ? x0 : x1}, std::pair{"y", 20.f}, std::pair{"pressure", 1.f}}) {
                    const auto id = f.linker.FindFieldRecursive(f.model.ObjectClass(point), field, "F");
                    REQUIRE(id);
                    f.model.InstanceSlots(point)[f.linker.Field(*id).slot] = {std::bit_cast<std::uint32_t>(value),
                                                                              SlotTag::cat1};
                }
                f.model.SetObjectElement(points, i, point);
            }
            const auto event =
                f.Static("Landroid/view/MotionEvent;", "obtain",
                         "(JJII[I[Landroid/view/MotionEvent$PointerCoords;IFFIIII)Landroid/view/MotionEvent;",
                         {VmValue::Long(0), VmValue::Long(time), VmValue::Int(action), VmValue::Int(2),
                          VmValue::Ref(ids), VmValue::Ref(points), VmValue::Int(0), VmValue::Float(1),
                          VmValue::Float(1), VmValue::Int(0), VmValue::Int(0), VmValue::Int(0x1002), VmValue::Int(0)})
                    .ref;
            f.On(view, "onTouchEvent", "(Landroid/view/MotionEvent;)Z", {VmValue::Ref(event)});
        };
        evaluate(
            "window.scrollTo(0,0);s.scrollTop=0;window.multi=[];for(const t of ['touchstart','touchmove','touchend'])s.addEventListener(t,e=>multi.push([t,e.touches.length,e.isTrusted]))");
        const auto pinch = [&](bool support, bool controls, bool prevent) {
            f.On(settings, "setSupportZoom", "(Z)V", {VmValue::Int(support)});
            f.On(settings, "setBuiltInZoomControls", "(Z)V", {VmValue::Int(controls)});
            evaluate(prevent ? "multi=[];window.prevent=true" : "multi=[];window.prevent=false");
            touch(0, 20, 20);
            pair(5 | (1 << 8), 10, 0, 20, 80);
            pair(2, 30, 1, 140, 20);
            pair(6, 50, 1, 140, 20);
            touch(1, 20, 20);
            REQUIRE(pump([&] { return evaluate("multi.at(-1)?.[1]===0") == "true"; }));
            CHECK(
                evaluate("multi") ==
                R"([["touchstart",1,true],["touchstart",2,true],["touchmove",2,true],["touchend",1,true],["touchend",0,true]])");
        };
        const auto scale = [&] { return f.On(view, "getScale", "()F").AsFloat(); };
        const auto original = scale();
        for (auto [support, controls, prevent] :
             {std::array{true, false, false}, std::array{false, true, false}, std::array{true, true, true}}) {
            pinch(support, controls, prevent);
            CHECK(evaluate("devicePixelRatio*innerWidth") == "320");
            CHECK(scale() == original);
        }
        pinch(true, true, false);
        REQUIRE(pump([&] { return scale() == original * 2 && evaluate("devicePixelRatio*innerWidth") == "160"; }));
        evaluate("window.taps=[];document.addEventListener('click',e=>taps.push([e.clientX,e.clientY,e.isTrusted]))");
        touch(0, 180, 80);
        touch(1, 180, 80);
        REQUIRE(pump([&] { return evaluate("taps.length>0") == "true"; }));
        CHECK(evaluate("taps") == "[[90,40,true]]");
#else
        CHECK(
            evaluate(
                "window.prevent=false;window.scrollTo(0,0);window.__ogplayInput.touch(0,0,[{id:0,x:10,y:10}],true);window.__ogplayInput.touch(5,1,[{id:0,x:10,y:10},{id:1,x:30,y:10}],true);window.__ogplayInput.touch(2,0,[{id:0,x:10,y:10},{id:1,x:50,y:10}],true);true") ==
            "true");
        REQUIRE(pump([&] { return evaluate("devicePixelRatio*innerWidth") == "160"; }));
        evaluate("window.__ogplayInput.touch(3,0,[{id:0,x:10,y:10},{id:1,x:50,y:10}],true)");
#endif
        evaluate("window.geo=0;navigator.geolocation.getCurrentPosition(()=>geo=99,e=>geo=e.code)");
        REQUIRE(pump([&] { return evaluate("geo") == "2"; }));
        finished = false;
        f.On(view, "reload", "()V");
        REQUIRE(pump([&] { return finished; }));
        CHECK(evaluate("typeof bridge") == "\"undefined\"");
        f.On(view, "getSettings", "()Landroid/webkit/WebSettings;");
        f.On(settings, "setSupportMultipleWindows", "(Z)V", {VmValue::Int(1)});
        f.On(settings, "setJavaScriptCanOpenWindowsAutomatically", "(Z)V", {VmValue::Int(1)});
        f.On(popup, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        const auto popup_settings = f.On(popup, "getSettings", "()Landroid/webkit/WebSettings;").ref;
        f.On(popup_settings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
        CHECK(evaluate("window.popup=window.open('file:///web-interaction/index.html');!!popup") == "true");
        REQUIRE(pump([&] { return popup_finished; }));
        f.On(popup, "destroy", "()V");
        const auto cookies =
            f.Static("Landroid/webkit/CookieManager;", "getInstance", "()Landroid/webkit/CookieManager;").ref;
        f.On(cookies, "setCookie", "(Ljava/lang/String;Ljava/lang/String;)V",
             {str("https://cookie.fixture/"), str("guest=one; Path=/")});
        finished = false;
        f.On(view, "loadDataWithBaseURL",
             "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
             {str("https://cookie.fixture/"), str("<body>cookie</body>"), str("text/html"), str("UTF-8"),
              str("https://cookie.fixture/")});
        REQUIRE(pump([&] { return finished; }));
        CHECK(evaluate("document.cookie.includes('guest=one')") == "true");
        evaluate("document.cookie='script=two; Path=/'");
        const auto cookie_value = f.vm.StringUtf8(
            f.On(cookies, "getCookie", "(Ljava/lang/String;)Ljava/lang/String;", {str("https://cookie.fixture/")}).ref);
        CHECK(cookie_value.find("script=two") != std::string::npos);
        f.On(cookies, "removeAllCookie", "()V");
        CHECK(evaluate("document.cookie") == "\"\"");
        f.On(settings, "setUseWideViewPort", "(Z)V", {VmValue::Int(1)});
        f.On(settings, "setLoadWithOverviewMode", "(Z)V", {VmValue::Int(1)});
        finished = false;
        f.On(view, "loadDataWithBaseURL",
             "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
             {str("https://viewport.fixture/"), str("<body style='width:980px'>wide</body>"), str("text/html"),
              str("UTF-8"), str("https://viewport.fixture/")});
        REQUIRE(pump([&] { return finished; }));
        CHECK(evaluate("Math.round(innerWidth)") == "980");
        f.On(view, "setInitialScale", "(I)V", {VmValue::Int(200)});
        finished = false;
        f.On(view, "loadDataWithBaseURL",
             "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
             {str("https://viewport.fixture/next"), str("<body>scaled</body>"), str("text/html"), str("UTF-8"),
              str("https://viewport.fixture/next")});
        REQUIRE(pump([&] { return finished; }));
        CHECK(evaluate("innerWidth*devicePixelRatio") == "160");
        const auto applicationInfo = f.On(activity, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;").ref;
        const auto sdk = f.linker.FindFieldRecursive(f.model.ObjectClass(applicationInfo), "targetSdkVersion", "I");
        REQUIRE(sdk);
        f.model.InstanceSlots(applicationInfo)[f.linker.Field(*sdk).slot] = {19, SlotTag::cat1};
        const auto modern = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        const auto modernRoots = f.vm.ProtectReferences(std::array{modern});
        f.On(modern, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        const auto modernSettings = f.On(modern, "getSettings", "()Landroid/webkit/WebSettings;").ref;
        f.On(modernSettings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
        f.On(modern, "addJavascriptInterface", "(Ljava/lang/Object;Ljava/lang/String;)V",
             {VmValue::Ref(object), str("bridge")});
        finished = false;
        f.On(modern, "loadData", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
             {str("<body>modern</body>"), str("text/html"), str("UTF-8")});
        REQUIRE(pump([&] { return finished; }));
        result.clear();
        f.On(modern, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
             {str("typeof bridge.add"), VmValue::Ref(receiver)});
        REQUIRE(pump([&] { return !result.empty(); }));
        CHECK(result == "\"undefined\"");
        f.On(modern, "destroy", "()V");
        // Once the page has settled, advancing guest uptime adds no periodic engine callback.
        evaluate("0");
        for (int i = 0; i < 5; ++i) {
            ogplay::hal::PumpWebContentEvents();
            REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
        }
        const auto referenceField = [&](VmObjectRef object, const char* name, const char* type) {
            const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(object), name, type);
            REQUIRE(field);
            return VmObjectRef{f.model.InstanceSlots(object)[f.linker.Field(*field).slot].bits};
        };
        const auto main = f.Static("Landroid/os/Looper;", "getMainLooper", "()Landroid/os/Looper;").ref;
        const auto queue = referenceField(main, "mQueue", "Landroid/os/MessageQueue;");
        for (auto message = referenceField(queue, "mMessages", "Landroid/os/Message;"); message.IsValid();
             message = referenceField(message, "next", "Landroid/os/Message;")) {
            const auto runnable = referenceField(message, "callback", "Ljava/lang/Runnable;");
            if (runnable.IsValid())
                CHECK(f.linker.Class(f.model.ObjectClass(runnable)).descriptor !=
                      "Lorg/ogplay/webview/HostWebEngine$Poll;");
        }
        const auto pending = f.context->next_scheduler_sequence;
        f.context->uptime_nanos.fetch_add(1'000'000'000);
        REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
        CHECK(f.context->next_scheduler_sequence == pending);
        f.On(view, "destroy", "()V");
    }
}

TEST_CASE("WebView storage query cancels when VM shuts down without a host UI reply") {
    auto available = ogplay::hal::CreateWebContent(false);
    if (!available) {
        MESSAGE("System WebView or WindowServer unavailable");
        return;
    }
    available.reset();
    std::atomic<bool> entered{};
    auto worker =
        IntrinsicClassBuilder::Class("Ltest/WebStorageWorker;", "Ljava/lang/Object;", {"Ljava/lang/Runnable;"});
    worker.VirtualMethod("run", "()V", [&](IntrinsicContext& c) {
        const auto owner = c.vm.Linker().ResolveDescriptor("Lorg/ogplay/webview/HostWebEngine;");
        const auto method = c.vm.Linker().FindDirectMethod(
            owner, "nativeStorage", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
        REQUIRE(method);
        const auto operation = c.vm.NewStringUtf8("get"), url = c.vm.NewStringUtf8("https://shutdown.fixture/");
        const auto roots = c.vm.ProtectReferences(std::array{operation, url});
        entered.store(true);
        const auto outcome =
            c.vm.Call(*method, std::array{VmValue::Ref(operation), VmValue::Ref(url), VmValue::Ref(VmObjectRef{})});
        return outcome.value;
    });
    AndroidValueVm f(InterpreterBackend::threaded, {std::move(worker).Build()});
    PrepareAndroidMainLooper(f.vm, f.context);
    const auto runnable = f.vm.NewIntrinsicInstance("Ltest/WebStorageWorker;");
    const auto thread = f.New("Ljava/lang/Thread;", "(Ljava/lang/Runnable;)V", {VmValue::Ref(runnable)});
    const auto roots = f.vm.ProtectReferences(std::array{thread, runnable});
    f.On(thread, "start", "()V");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!entered.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    REQUIRE(entered.load());
    // Do not pump the UI queue: this reproduces teardown joining a CookieManager caller.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    f.threads.Shutdown();
    CHECK(f.threads.LiveCount() == 0);
    CHECK_FALSE(f.threads.TakeFailure());
}

TEST_CASE("WebView JavaBridge annotated methods and Chromium 30 conversions") {
    if (!ogplay::hal::CreateWebContent(false)) return;
    for (const int sdk : {16, 19}) {
        bool finished = false;
        std::string result;
        auto callback = IntrinsicClassBuilder::Class("Ltest/BridgeConversionResult;", "Ljava/lang/Object;",
                                                     {"Landroid/webkit/ValueCallback;"});
        callback.VirtualMethod("onReceiveValue", "(Ljava/lang/Object;)V", [&](IntrinsicContext& c) {
            result = c.vm.StringUtf8(c.arguments[0].ref);
            return VmValue::Void();
        });
        auto client = IntrinsicClassBuilder::Class("Ltest/BridgeConversionClient;", "Landroid/webkit/WebViewClient;");
        client.VirtualMethod("onPageFinished", "(Landroid/webkit/WebView;Ljava/lang/String;)V", [&](IntrinsicContext&) {
            finished = true;
            return VmValue::Void();
        });
        AndroidValueVm f(InterpreterBackend::threaded, {std::move(callback).Build(), std::move(client).Build()}, false,
                         "webview_bridge.dex");
        f.context->target_sdk_version = static_cast<std::uint32_t>(sdk);
        PrepareAndroidMainLooper(f.vm, f.context);
        auto activity = f.New("Landroid/app/Activity;");
        auto view = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
        auto object = f.New("Lwebtest/Bridge;");
        auto receiver = f.vm.NewIntrinsicInstance("Ltest/BridgeConversionResult;");
        auto listener = f.vm.NewIntrinsicInstance("Ltest/BridgeConversionClient;");
        auto roots = f.vm.ProtectReferences(std::array{activity, view, object, receiver, listener});
        const auto str = [&](const std::string& s) { return VmValue::Ref(f.vm.NewStringUtf8(s)); };
        auto settings = f.On(view, "getSettings", "()Landroid/webkit/WebSettings;").ref;
        f.On(settings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
        f.On(view, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
        f.On(view, "addJavascriptInterface", "(Ljava/lang/Object;Ljava/lang/String;)V",
             {VmValue::Ref(object), str("bridge")});
        f.On(view, "loadData", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
             {str("<body>bridge</body>"), str("text/html"), str("UTF-8")});
        const auto pump = [&](const auto& predicate) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            do {
                ogplay::hal::PumpWebContentEvents();
                REQUIRE_FALSE(DispatchFixtureMessages(f.vm, *f.context));
                if (predicate()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        };
        REQUIRE(pump([&] { return finished; }));
        const auto evaluate = [&](const std::string& source) {
            result.clear();
            f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
                 {str(source), VmValue::Ref(receiver)});
            REQUIRE(pump([&] { return !result.empty(); }));
            return result;
        };
        CHECK(evaluate("[bridge.annotated(),typeof bridge.hidden,typeof bridge.getClass]") ==
              (sdk >= 17 ? "[42,\"undefined\",\"undefined\"]" : "[42,\"function\",\"function\"]"));
        CHECK(evaluate("[bridge.echo(null)===undefined,bridge.echo(undefined),bridge.echo({}),bridge.echo(NaN)]") ==
              "[true,\"undefined\",\"undefined\",\"nan\"]");
        CHECK(
            evaluate("[bridge.byteValue(258.9),bridge.byteValue(-129),bridge.charValue(65.9),bridge.charValue(65)]") ==
            "[2,127,0,65]");
        CHECK(
            evaluate(
                "[bridge.intArray([2,3]),bridge.intArray({0:2,1:3,length:2}),bridge.intArray({}),bridge.intArray(null)]") ==
            "[4,4,-1,-1]");
        CHECK(evaluate("[bridge.strings([5])===undefined,bridge.strings(['x'])]") == "[true,\"x\"]");
        CHECK(
            evaluate(
                "[bridge.object({}),bridge.object(null),bridge.object(undefined),bridge.object(bridge.self())===bridge]") ==
            "[null,null,null,true]");
        CHECK(evaluate("bridge.arrayResult()===undefined") == "true");
        const auto calls = f.linker.FindFieldRecursive(f.model.ObjectClass(object), "calls", "I");
        REQUIRE(calls);
        CHECK(f.model.InstanceSlots(object)[f.linker.Field(*calls).slot].bits == 0);
        if (sdk < 17) CHECK(evaluate("bridge.getClass().getName()") == "\"webtest.Bridge\"");
        f.On(view, "destroy", "()V");
    }
}

TEST_CASE("WebView beforeunload client and default dialogs and fullscreen video custom View") {
    if (!ogplay::hal::CreateWebContent(false)) {
        MESSAGE("System WebView or WindowServer unavailable; skipping beforeunload and fullscreen");
        return;
    }
    std::string result, unload_message, unload_url, finished_url;
    bool finished = false;
    int unload_mode = 1, unloads = 0, shown = 0, hidden = 0;
    VmObjectRef custom_view, custom_callback;
    AndroidValueVm* fixture = nullptr;
    auto callback =
        IntrinsicClassBuilder::Class("Ltest/UnloadResult;", "Ljava/lang/Object;", {"Landroid/webkit/ValueCallback;"});
    callback.VirtualMethod("onReceiveValue", "(Ljava/lang/Object;)V", [&](IntrinsicContext& c) {
        result = c.vm.StringUtf8(c.arguments[0].ref);
        return VmValue::Void();
    });
    auto client = IntrinsicClassBuilder::Class("Ltest/UnloadClient;", "Landroid/webkit/WebViewClient;");
    client.VirtualMethod("onPageFinished", "(Landroid/webkit/WebView;Ljava/lang/String;)V", [&](IntrinsicContext& c) {
        finished = true;
        finished_url = c.vm.StringUtf8(c.arguments[1].ref);
        return VmValue::Void();
    });
    auto chrome = IntrinsicClassBuilder::Class("Ltest/UnloadChrome;", "Landroid/webkit/WebChromeClient;");
    chrome.VirtualMethod("onJsBeforeUnload",
                         "(Landroid/webkit/WebView;Ljava/lang/String;Ljava/lang/String;Landroid/webkit/JsResult;)Z",
                         [&](IntrinsicContext& c) {
                             ++unloads;
                             unload_url = c.vm.StringUtf8(c.arguments[1].ref);
                             unload_message = c.vm.StringUtf8(c.arguments[2].ref);
                             if (unload_mode == 0) return VmValue::Int(0);
                             fixture->On(c.arguments[3].ref, unload_mode == 1 ? "cancel" : "confirm", "()V");
                             return VmValue::Int(1);
                         });
    chrome.VirtualMethod("onShowCustomView",
                         "(Landroid/view/View;Landroid/webkit/WebChromeClient$CustomViewCallback;)V",
                         [&](IntrinsicContext& c) {
                             ++shown;
                             custom_view = c.arguments[0].ref;
                             custom_callback = c.arguments[1].ref;
                             return VmValue::Void();
                         });
    chrome.VirtualMethod("onHideCustomView", "()V", [&](IntrinsicContext&) {
        ++hidden;
        return VmValue::Void();
    });
    AndroidValueVm f(InterpreterBackend::threaded,
                     {std::move(callback).Build(), std::move(client).Build(), std::move(chrome).Build()});
    fixture = &f;
    PrepareAndroidMainLooper(f.vm, f.context);
    const auto activity = f.New("Landroid/app/Activity;");
    const auto view = f.New("Landroid/webkit/WebView;", "(Landroid/content/Context;)V", {VmValue::Ref(activity)});
    const auto receiver = f.vm.NewIntrinsicInstance("Ltest/UnloadResult;");
    const auto listener = f.vm.NewIntrinsicInstance("Ltest/UnloadClient;");
    const auto chrome_client = f.vm.NewIntrinsicInstance("Ltest/UnloadChrome;");
    const auto roots = f.vm.ProtectReferences(std::array{activity, view, receiver, listener, chrome_client});
    const auto str = [&](std::string_view value) { return VmValue::Ref(f.vm.NewStringUtf8(value)); };
    f.On(view, "setWebViewClient", "(Landroid/webkit/WebViewClient;)V", {VmValue::Ref(listener)});
    f.On(view, "setWebChromeClient", "(Landroid/webkit/WebChromeClient;)V", {VmValue::Ref(chrome_client)});
    const auto settings = f.On(view, "getSettings", "()Landroid/webkit/WebSettings;").ref;
    f.On(settings, "setJavaScriptEnabled", "(Z)V", {VmValue::Int(1)});
    f.On(view, "layout", "(IIII)V", {VmValue::Int(0), VmValue::Int(0), VmValue::Int(320), VmValue::Int(180)});
    const auto pump = [&](const auto& predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        do {
            ogplay::hal::PumpWebContentEvents();
            f.context->uptime_nanos.fetch_add(20'000'000);
            QueueAndroidDisplayFrame(f.vm.ExecutionLock(), *f.context);
            const auto error = DispatchFixtureMessages(f.vm, *f.context);
            REQUIRE_MESSAGE(!error, error.value_or(""));
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    const auto settle = [&] { pump([] { return false; }); };
    const auto evaluate = [&](std::string_view script) {
        result.clear();
        f.On(view, "evaluateJavascript", "(Ljava/lang/String;Landroid/webkit/ValueCallback;)V",
             {str(script), VmValue::Ref(receiver)});
        REQUIRE(pump([&] { return !result.empty(); }));
        return result;
    };
    const auto url = [&] { return f.vm.StringUtf8(f.On(view, "getUrl", "()Ljava/lang/String;").ref); };
    const auto load = [&](std::string_view target) {
        finished = false;
        f.On(view, "loadUrl", "(Ljava/lang/String;)V", {str(target)});
    };
    const std::string first =
        "<body style='margin:0;background:#f00'><video id=v style='width:40px;height:30px'></video><script>"
        "window.calls=[];window.onbeforeunload=()=>{calls.push('attr');return 'leave-attr'};"
        "addEventListener('beforeunload',()=>calls.push('listener'));"
        "document.addEventListener('touchstart',e=>window.touch=[e.touches[0].clientX,e.touches[0].clientY])</script>";
    const std::string second = "<body>second</body>";
    const auto bytes = [](const std::string& text) {
        const auto span = std::as_bytes(std::span{text});
        return std::vector<std::byte>(span.begin(), span.end());
    };
    f.context->vfs->Mount(VfsSource::apk, "/unload",
                          std::array{VfsMountEntry{"a.html", bytes(first)}, VfsMountEntry{"b.html", bytes(second)}});
    const std::string a = "file:///unload/a.html", b = "file:///unload/b.html";
    load(a);
    REQUIRE(pump([&] { return finished; }));

    // Client cancels: the application load is dropped and both handlers ran once.
    load(b);
    REQUIRE(pump([&] { return unloads == 1; }));
    CHECK(unload_message == "leave-attr");
    CHECK(unload_url == b);
    CHECK(evaluate("[location.pathname,calls]") == "[\"/unload/a.html\",[\"listener\",\"attr\"]]");
    CHECK(url() == a);
    // Page navigation consults the client the same way; fragments do not unload.
    evaluate("location.href='b.html';0");
    REQUIRE(pump([&] { return unloads == 2; }));
    CHECK(unload_url == a);
    evaluate("location.hash='frag';0");
    settle();
    CHECK(unloads == 2);
    CHECK(evaluate("[location.pathname,calls.length]") == "[\"/unload/a.html\",4]");

    // Fullscreen video: page overlay and a custom View that draws and routes input.
    const auto canvas_bitmap = [&](int width, int height) {
        return f
            .Static("Landroid/graphics/Bitmap;", "createBitmap",
                    "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;",
                    {VmValue::Int(width), VmValue::Int(height),
                     f.Static("Landroid/graphics/Bitmap$Config;", "valueOf",
                              "(Ljava/lang/String;)Landroid/graphics/Bitmap$Config;", {str("ARGB_8888")})})
            .ref;
    };
    const auto pixel = [&](VmObjectRef bitmap, int x, int y) {
        return static_cast<std::uint32_t>(
            f.On(bitmap, "getPixel", "(II)I", {VmValue::Int(x), VmValue::Int(y)}).AsInt());
    };
    const auto page = canvas_bitmap(320, 180);
    const auto page_canvas = f.New("Landroid/graphics/Canvas;", "(Landroid/graphics/Bitmap;)V", {VmValue::Ref(page)});
    const auto full = canvas_bitmap(640, 480);
    const auto full_canvas = f.New("Landroid/graphics/Canvas;", "(Landroid/graphics/Bitmap;)V", {VmValue::Ref(full)});
    const auto drawing = f.vm.ProtectReferences(std::array{page, page_canvas, full, full_canvas});
    REQUIRE(pump([&] {
        f.On(view, "draw", "(Landroid/graphics/Canvas;)V", {VmValue::Ref(page_canvas)});
        return pixel(page, 300, 160) == 0xffff0000U;
    }));
    CHECK(evaluate("v.webkitEnterFullscreen();[v.webkitDisplayingFullscreen,getComputedStyle(v).position]") ==
          "[true,\"fixed\"]");
    REQUIRE(pump([&] { return shown == 1; }));
    REQUIRE(custom_view.IsValid());
    const auto custom = f.vm.ProtectReferences(std::array{custom_view, custom_callback});
    CHECK(f.linker.Class(f.model.ObjectClass(custom_view)).descriptor ==
          "Lorg/ogplay/webview/Provider$FullscreenView;");
    // The app hides its WebView as usual; frames keep arriving for the custom View.
    f.On(view, "setVisibility", "(I)V", {VmValue::Int(8)});
    f.On(custom_view, "layout", "(IIII)V", {VmValue::Int(0), VmValue::Int(0), VmValue::Int(640), VmValue::Int(480)});
    REQUIRE(pump([&] {
        f.On(custom_view, "draw", "(Landroid/graphics/Canvas;)V", {VmValue::Ref(full_canvas)});
        return pixel(full, 600, 400) == 0xff000000U && pixel(full, 600, 120) == 0xff000000U;
    }));
    f.On(view, "draw", "(Landroid/graphics/Canvas;)V", {VmValue::Ref(page_canvas)});
    CHECK(pixel(page, 300, 160) == 0xff000000U);
    for (const int action : {0, 1}) {
        const auto event = f.Static("Landroid/view/MotionEvent;", "obtain", "(JJIFFI)Landroid/view/MotionEvent;",
                                    {VmValue::Long(0), VmValue::Long(0), VmValue::Int(action), VmValue::Float(320),
                                     VmValue::Float(240), VmValue::Int(0)})
                               .ref;
        f.On(custom_view, "onTouchEvent", "(Landroid/view/MotionEvent;)Z", {VmValue::Ref(event)});
    }
    // 640x480 letterboxes the 320x180 page at scale 2 from y=60.
    REQUIRE(pump([&] { return evaluate("window.touch||null") == "[160,90]"; }));
    // The app dismisses through the callback: the page leaves fullscreen and hide is reported.
    f.On(custom_callback, "onCustomViewHidden", "()V");
    REQUIRE(pump([&] { return hidden == 1; }));
    CHECK(evaluate("[v.webkitDisplayingFullscreen,getComputedStyle(v).position]") == "[false,\"static\"]");
    f.On(view, "setVisibility", "(I)V", {VmValue::Int(0)});
    evaluate("v.webkitEnterFullscreen();0");
    REQUIRE(pump([&] { return shown == 2; }));
    evaluate("v.webkitExitFullscreen();0");
    REQUIRE(pump([&] { return hidden == 2; }));
    evaluate("document.body.webkitRequestFullscreen();0");
    settle();
    CHECK(shown == 2);
    const auto degraded = std::string(ogplay::base::kUiDegradedWarningPrefix) + "WebView.elementFullscreen";
    CHECK(std::ranges::any_of(f.ledger.Warnings(), [&](const auto& warning) { return warning.id == degraded; }));
    // Entering fullscreen and then navigating away also reports the hide.
    evaluate("v.webkitEnterFullscreen();0");
    REQUIRE(pump([&] { return shown == 3; }));

    // Default path: ROM JsDialogHelper shows the API19 unload dialog.
    unload_mode = 0;
    const auto windows =
        f.Static("Landroid/view/WindowManagerGlobal;", "getInstance", "()Landroid/view/WindowManagerGlobal;").ref;
    const auto views_field =
        f.linker.FindFieldRecursive(f.model.ObjectClass(windows), "mViews", "Ljava/util/ArrayList;");
    REQUIRE(views_field);
    const auto views = VmObjectRef{f.model.InstanceSlots(windows)[f.linker.Field(*views_field).slot].bits};
    const auto click = [&](int button) {
        const auto before = f.On(views, "size", "()I").AsInt();
        load(b);
        REQUIRE(pump([&] { return f.On(views, "size", "()I").AsInt() > before; }));
        const auto decor = f.On(views, "get", "(I)Ljava/lang/Object;", {VmValue::Int(before)}).ref;
        const auto message = f.On(decor, "findViewById", "(I)Landroid/view/View;", {VmValue::Int(16908299)}).ref;
        REQUIRE(message.IsValid());
        const auto text = f.On(message, "getText", "()Ljava/lang/CharSequence;").ref;
        CHECK(f.vm.StringUtf8(f.On(text, "toString", "()Ljava/lang/String;").ref) ==
              "leave-attr\n\nAre you sure you want to navigate away from this page?");
        const auto target = f.On(decor, "findViewById", "(I)Landroid/view/View;", {VmValue::Int(button)}).ref;
        REQUIRE(target.IsValid());
        CHECK(f.vm.StringUtf8(
                  f.On(f.On(target, "getText", "()Ljava/lang/CharSequence;").ref, "toString", "()Ljava/lang/String;")
                      .ref) == (button == 16908313 ? "Leave this Page" : "Stay on this Page"));
        CHECK(f.On(target, "performClick", "()Z").AsInt() == 1);
    };
    click(16908314);
    settle();
    CHECK_FALSE(finished);
    CHECK(evaluate("location.pathname") == "\"/unload/a.html\"");
    CHECK(hidden == 2);
    click(16908313);
    REQUIRE(pump([&] { return finished; }));
    CHECK(finished_url == b);
    CHECK(hidden == 3);
    CHECK(unloads == 4);

    // A page without handlers navigates without a callback; client confirm proceeds.
    unload_mode = 2;
    load(a);
    REQUIRE(pump([&] { return finished; }));
    CHECK(unloads == 4);
    load(b);
    REQUIRE(pump([&] { return finished; }));
    CHECK(unloads == 5);
    CHECK(finished_url == b);
    f.On(view, "destroy", "()V");
}
