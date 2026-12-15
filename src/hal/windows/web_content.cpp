#include "ogplay/hal/web_content.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/base/json.h"
#include "ogplay/base/logger.h"
#include "web_content_capture.h"
#include "host_events.h"

#include <SDL3/SDL.h>
#include <WebView2EnvironmentOptions.h>
#include <shlwapi.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <wrl.h>
#include <winrt/base.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>

namespace ogplay::hal {
namespace {
using base::JsonDocument;
using base::JsonValue;
using base::JsonWriter;
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
const DWORD kUiThread = GetCurrentThreadId();

bool IsUiThread() {
    // A shared core can be loaded before SDL establishes its UI owner.
    // Once video is initialized its explicit main-thread identity is authoritative.
    return SDL_WasInit(SDL_INIT_VIDEO) ? SDL_IsMainThread() : GetCurrentThreadId() == kUiThread;
}

std::mutex queue_mutex;
std::deque<std::function<void()>> ui_queue;
std::atomic<unsigned> retiring_environments{};
std::atomic_uint active_web_contents{};

void Trace(const std::string& message) {
    static const bool enabled = HostEnvironmentValue("OGPLAY_WEBVIEW_TRACE") == "1";
    if (!enabled) return;
    static base::Logger logger;
    static const bool sink = [] {
        logger.AddSink(std::make_shared<base::ConsoleSink>());
        return true;
    }();
    logger.Write(base::LogLevel::info, "hal.webview", message, {}, {}, {.mode = base::RateLimitMode::none});
}

void EngineLog(const std::string& message) {
    static base::Logger logger;
    static const bool sink = [] {
        logger.AddSink(std::make_shared<base::ConsoleSink>());
        return true;
    }();
    logger.Write(base::LogLevel::info, "hal.webview", message, {}, {}, {.mode = base::RateLimitMode::none});
}

std::wstring Wide(const std::string& text) {
    if (text.empty()) return {};
    const int n =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!n) throw std::invalid_argument("invalid WebView UTF-8");
    std::wstring out(n, 0);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string Utf8(const wchar_t* text) {
    if (!text || !*text) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    out.pop_back();
    return out;
}

std::string String(JsonValue value) {
    return std::string(value.String().value_or(""));
}

JsonValue Member(JsonValue value, const char* name) {
    return value.Member(name).value_or(JsonValue{});
}

std::optional<JsonDocument> Parse(const std::string& text) {
    base::JsonParseError error;
    return JsonDocument::ParseStrict(text, error, 16U * 1024U * 1024U);
}

std::string Quote(const std::string& text) {
    JsonWriter w;
    return w.Serialize(w.String(text));
}

std::string HostUrl(std::string url) {
    if (url.starts_with("ogfile:///")) url.replace(0, 10, "ogfile://guest/");
    return url;
}

std::string GuestUrl(std::string url) {
    if (url.starts_with("ogfile://guest/")) url.replace(0, 15, "ogfile:///");
    return url;
}

void Check(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("WebView2 HRESULT " + std::to_string(hr));
}

template <class Getter>
std::string ReadText(Getter fn) {
    LPWSTR text{};
    fn(&text);
    auto out = Utf8(text);
    CoTaskMemFree(text);
    return out;
}

void DrainUi() {
    if (!IsUiThread()) return;
    static const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(apartment)) {
        Trace("STA initialization failed " + std::to_string(apartment));
        return;
    }
    std::deque<std::function<void()>> work;
    {
        std::lock_guard lock(queue_mutex);
        work.swap(ui_queue);
    }
    for (auto& fn : work)
        fn();
}

void Main(std::function<void()> fn) {
    {
        std::lock_guard lock(queue_mutex);
        ui_queue.push_back(std::move(fn));
    }
    WakeWebContentUi();
    // WebView2 forbids reentrant teardown in its callbacks. Always defer even
    // on the STA: a late CookieManager/controller completion may release its
    // last owner here after a VM has already cancelled the request.
    if (!IsUiThread() && SDL_WasInit(SDL_INIT_EVENTS)) SDL_RunOnMainThread([](void*) { DrainUi(); }, nullptr, false);
}

ComPtr<IStream> Stream(const std::vector<std::byte>& bytes) {
    ComPtr<IStream> result;
    result.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), static_cast<UINT>(bytes.size())));
    return result;
}

HWND Carrier() {
    static const ATOM atom = [] {
        WNDCLASSW c{};
        c.hInstance = GetModuleHandleW(nullptr);
        c.lpfnWndProc = DefWindowProcW;
        c.lpszClassName = L"OGPlayGuestWebContent";
        return RegisterClassW(&c);
    }();
    if (!atom) return nullptr;
    // NOACTIVATE alone permits WebView2 to take focus on pointer down.
    // SDL then loses focus and cancels the gesture before the first move.
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, MAKEINTRESOURCEW(atom), L"", WS_POPUP | WS_DISABLED, 0,
                           0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

bool Available() {
    LPWSTR version{};
    const HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &version);
    int comparison{};
    const auto compatible = SUCCEEDED(hr) && version &&
                            SUCCEEDED(CompareBrowserVersions(version, L"110.0.1661.34", &comparison)) &&
                            comparison >= 0;
    CoTaskMemFree(version);
    if (!compatible) return false;
    const auto desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return false;
    CloseDesktop(desktop);
    return true;
}

struct Shared {
    std::mutex mutex;
    bool closed{};
    std::deque<WebContentEvent> events;
    std::optional<WebContentFrame> frame;
    std::string session;
    std::function<void()> wake;

    void Event(std::string type, std::string id = {}, std::string value = {}, std::string detail = {}) {
        Trace("event " + type + " " + id);
        if (type == "started" || type == "resource" || type == "error") Trace("target " + value);
        std::lock_guard lock(mutex);
        if (closed) return;
        const bool notify = events.empty();
        events.push_back({std::move(type), std::move(id), std::move(value), std::move(detail)});
        if (notify && wake) wake();
    }
};

// Public environment and controller options are immutable after creation.
// A private profile shares the process environment but has independent memory
// cookies/storage. The registry contains only weak OGPlay environment owners.
struct Environment : std::enable_shared_from_this<Environment> {
    ComPtr<ICoreWebView2Environment> env;
    WebContentProxy proxy;
    std::filesystem::path directory;
    bool temporary{}, done{}, failed{};
    std::vector<std::function<void()>> waiting;

    ~Environment() {
        auto path = directory;
        const bool cleanup = temporary;
        auto native = std::make_shared<ComPtr<ICoreWebView2Environment>>(std::move(env));
        Main([native, path, cleanup] {
            if (cleanup && *native) {
                ComPtr<ICoreWebView2Environment5> e5;
                if (SUCCEEDED(native->As(&e5))) {
                    // Keep only the COM environment alive until its browser has
                    // exited. This handler has no VM/store/Host references.
                    auto keeper = std::make_shared<ComPtr<ICoreWebView2Environment5>>(e5);
                    auto token = std::make_shared<EventRegistrationToken>();
                    const auto hr = e5->add_BrowserProcessExited(
                        Callback<ICoreWebView2BrowserProcessExitedEventHandler>(
                            [keeper, token, path](ICoreWebView2Environment*,
                                                  ICoreWebView2BrowserProcessExitedEventArgs*) {
                                (*keeper)->remove_BrowserProcessExited(*token);
                                keeper->Reset();
                                std::error_code error;
                                std::filesystem::remove_all(path, error);
                                --retiring_environments;
                                return S_OK;
                            })
                            .Get(),
                        token.get());
                    if (FAILED(hr))
                        keeper->Reset();
                    else
                        ++retiring_environments;
                }
            }
            native->Reset();
            // BrowserProcessExited owns eventual deletion: child processes may
            // retain the directory briefly after the last controller closes.
            if (cleanup) {
                std::error_code error;
                std::filesystem::remove_all(path, error);
            }
        });
    }

    void Ready(std::function<void()> fn) {
        if (done)
            fn();
        else
            waiting.push_back(std::move(fn));
    }

    void Start() {
        auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
        std::string args =
            "--no-first-run --touch-events=enabled --disable-quic --disable-background-networking --dns-prefetch-disable "
            "--force-webrtc-ip-handling-policy=disable_non_proxied_udp "
            "--webrtc-ip-handling-policy=disable_non_proxied_udp --proxy-bypass-list=<-loopback> "
            "--proxy-server=http://127.0.0.1:" +
            std::to_string(proxy.port ? proxy.port : 9);
        Check(options->put_AdditionalBrowserArguments(Wide(args).c_str()));
        auto file = Microsoft::WRL::Make<CoreWebView2CustomSchemeRegistration>(L"ogfile");
        auto content = Microsoft::WRL::Make<CoreWebView2CustomSchemeRegistration>(L"ogcontent");
        file->put_TreatAsSecure(TRUE);
        content->put_TreatAsSecure(TRUE);
        file->put_HasAuthorityComponent(TRUE);
        content->put_HasAuthorityComponent(TRUE);
        const wchar_t* origins[] = {L"*"};
        file->SetAllowedOrigins(1, origins);
        content->SetAllowedOrigins(1, origins);
        ICoreWebView2CustomSchemeRegistration* schemes[] = {file.Get(), content.Get()};
        Check(options->SetCustomSchemeRegistrations(2, schemes));
        const auto self = shared_from_this();
        const auto complete = [self](HRESULT hr, ICoreWebView2Environment* result) {
            Trace("environment result " + std::to_string(hr));
            self->env = result;
            self->failed = FAILED(hr) || !result;
            self->done = true;
            auto tasks = std::move(self->waiting);
            for (auto& fn : tasks)
                fn();
            return S_OK;
        };
        const auto hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, directory.c_str(), options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(complete).Get());
        if (FAILED(hr)) complete(hr, nullptr);
    }
};

struct Store : WebContentStorage, std::enable_shared_from_this<Store> {
    std::shared_ptr<Environment> environment;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    ComPtr<ICoreWebView2CookieManager> cookies;
    HWND carrier{};
    bool done{}, failed{}, private_profile{};
    std::string profile;
    std::vector<std::function<void()>> waiting;

    ~Store() override {
        auto c = std::make_shared<ComPtr<ICoreWebView2Controller>>(std::move(controller));
        auto w = std::make_shared<ComPtr<ICoreWebView2>>(std::move(web));
        auto k = std::make_shared<ComPtr<ICoreWebView2CookieManager>>(std::move(cookies));
        auto env = std::move(environment);
        auto hwnd = carrier;
        Main([c, w, k, env, hwnd] {
            if (*c) (*c)->Close();
            k->Reset();
            w->Reset();
            c->Reset();
            if (hwnd) DestroyWindow(hwnd);
        });
    }

    void Ready(std::function<void()> fn) {
        if (done)
            fn();
        else
            waiting.push_back(std::move(fn));
    }

    void Start() {
        const auto self = shared_from_this();
        environment->Ready([self] {
            auto finish = [self](HRESULT hr, ICoreWebView2Controller* c) {
                Trace("store controller result " + std::to_string(hr));
                self->failed = FAILED(hr) || !c;
                if (c) {
                    self->controller = c;
                    c->put_IsVisible(FALSE);
                    c->get_CoreWebView2(&self->web);
                    ComPtr<ICoreWebView2_2> w2;
                    if (SUCCEEDED(self->web.As(&w2))) w2->get_CookieManager(&self->cookies);
                    self->failed = !self->cookies;
                }
                self->done = true;
                auto tasks = std::move(self->waiting);
                for (auto& fn : tasks)
                    fn();
                return S_OK;
            };
            if (self->environment->failed) {
                finish(E_FAIL, nullptr);
                return;
            }
            self->carrier = Carrier();
            ComPtr<ICoreWebView2Environment10> e10;
            if (FAILED(self->environment->env.As(&e10)) || !self->carrier) {
                finish(E_FAIL, nullptr);
                return;
            }
            ComPtr<ICoreWebView2ControllerOptions> options;
            e10->CreateCoreWebView2ControllerOptions(&options);
            options->put_ProfileName(Wide(self->profile).c_str());
            options->put_IsInPrivateModeEnabled(self->private_profile);
            auto hr = e10->CreateCoreWebView2ControllerWithOptions(
                self->carrier, options.Get(),
                Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(finish).Get());
            if (FAILED(hr)) finish(hr, nullptr);
        });
    }

    void Command(std::string operation, std::string url, std::string value,
                 std::function<void(std::string)> complete) override;
};

struct Host : std::enable_shared_from_this<Host> {
    std::shared_ptr<Shared> state = std::make_shared<Shared>();
    std::shared_ptr<std::atomic<std::shared_ptr<Shared>>> frame_route =
        std::make_shared<std::atomic<std::shared_ptr<Shared>>>(state);
    std::shared_ptr<Host> forward;
    std::atomic<int> initialized{};
    std::shared_ptr<Store> store;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2CompositionController> composition;
    ComPtr<ICoreWebView2> web;
    std::unique_ptr<windows::WebContentCapture> capture;
    HWND carrier{};
    bool network{}, closed{}, ready{}, busy{}, visible{}, multiple_windows{};
    bool engine_visible{};
    int width{1}, height{1};
    int auth_error{};
    float density{1};
    double zoom{1};
    bool paused{}, pinch_enabled{};
    std::vector<WebTouchPoint> contacts;
    int primary_id{};
    UINT32 touch_frame{};
    std::uint64_t touch_start{}, touch_time{};
    unsigned sequence{};
    UINT64 allowed_navigation{};
    UINT64 denied_navigation{};
    bool auth_retry{};
    std::string pending_url;
    std::string script_id, document_script, app_navigation, current_url;
    std::deque<std::function<void()>> commands;
    std::map<std::string, std::function<void(std::optional<std::string>)>> replies;
    std::map<std::string, std::function<void(bool)>> decisions;
    std::optional<std::pair<std::string, UINT64>> document_request;

    struct ResourceRequest {
        ComPtr<ICoreWebView2WebResourceRequestedEventArgs> args;
        ComPtr<ICoreWebView2Deferral> deferral;
    };

    std::map<std::string, ResourceRequest> resources;
    std::map<std::string, std::shared_ptr<Host>> children;
    std::function<void()> adopt_complete;
    std::optional<std::tuple<std::string, std::vector<std::byte>, std::string, std::string>> inline_data;
    std::vector<int> history_ids;
    int history_index{};

    std::string Key() { return std::to_string(++sequence); }

    // WebView2 treats UP | CANCELED as a successful tap. Hiding the
    // composition controller releases all contacts with trusted touchcancel.
    void CancelTouch() {
        if (contacts.empty()) return;
        contacts.clear();
        Check(controller->put_IsVisible(FALSE));
        if (engine_visible) Check(controller->put_IsVisible(TRUE));
    }

    void SendTouch(const WebTouchPoint& point, WebTouchPhase phase) {
        const bool down = phase == WebTouchPhase::down;
        const bool up = phase == WebTouchPhase::up;
        ComPtr<ICoreWebView2Environment3> environment;
        Check(store->environment->env.As(&environment));
        ComPtr<ICoreWebView2PointerInfo> info;
        Check(environment->CreateCoreWebView2PointerInfo(&info));
        auto flags = POINTER_FLAG_CONFIDENCE | (point.id == primary_id ? POINTER_FLAG_PRIMARY : 0);
        flags |= down ? POINTER_FLAG_DOWN | POINTER_FLAG_NEW : up ? POINTER_FLAG_UP : POINTER_FLAG_UPDATE;
        if (!up) flags |= POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON;
        Check(info->put_PointerKind(PT_TOUCH));
        Check(info->put_PointerId(static_cast<UINT32>(point.id) + 1));
        Check(info->put_FrameId(touch_frame));
        Check(info->put_PointerFlags(flags));
        Check(info->put_Time(static_cast<UINT32>(touch_time)));
        Check(info->put_HistoryCount(1));
        Check(info->put_ButtonChangeKind(down ? POINTER_CHANGE_FIRSTBUTTON_DOWN
                                         : up ? POINTER_CHANGE_FIRSTBUTTON_UP
                                              : POINTER_CHANGE_NONE));
        // Controller bounds and input are in physical WebView pixels. Map
        // our virtual contact surface to hundredths of a millimeter.
        const auto dpi = std::max(1L, std::lround(96 * density));
        const auto metric = [dpi](LONG px) { return MulDiv(px, 2540, dpi); };
        const POINT px{std::lround(point.x), std::lround(point.y)};
        // WebView2 moves the system cursor to the screen position of a touch
        // down. Align the invisible carrier with the current cursor so SDL
        // never interprets that warp as a drag. Leave view-local input intact.
        if (down) {
            POINT cursor{};
            if (GetCursorPos(&cursor) && SetWindowPos(carrier, nullptr, cursor.x - px.x, cursor.y - px.y, 0, 0,
                                                      SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER))
                Check(controller->NotifyParentWindowPositionChanged());
        }
        const POINT hm{metric(px.x), metric(px.y)};
        Check(info->put_PointerDeviceRect({0, 0, metric(width), metric(height)}));
        Check(info->put_DisplayRect({0, 0, width, height}));
        Check(info->put_PixelLocation(px));
        Check(info->put_PixelLocationRaw(px));
        Check(info->put_HimetricLocation(hm));
        Check(info->put_HimetricLocationRaw(hm));
        const LONG radius = std::max(1L, std::lround(2 * density));
        const RECT area{px.x - radius, px.y - radius, px.x + radius, px.y + radius};
        Check(info->put_TouchMask(TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE));
        Check(info->put_TouchContact(area));
        Check(info->put_TouchContactRaw(area));
        Check(info->put_TouchPressure(up ? 0 : static_cast<UINT32>(std::clamp(point.pressure, 0.f, 1.f) * 1024)));
        const auto kind = down ? COREWEBVIEW2_POINTER_EVENT_KIND_DOWN
                          : up ? COREWEBVIEW2_POINTER_EVENT_KIND_UP
                               : COREWEBVIEW2_POINTER_EVENT_KIND_UPDATE;
        Check(composition->SendPointerInput(kind, info.Get()));
    }

    void Touch(const WebTouchEvent& event) {
        if (event.phase == WebTouchPhase::cancel) return CancelTouch();
        if (paused || !engine_visible || event.changed_index >= event.points.size()) return;
        const bool down = event.phase == WebTouchPhase::down;
        const auto& changed = event.points[event.changed_index];
        if (down && event.points.size() == 1) {
            CancelTouch();
            primary_id = changed.id;
            touch_start = touch_time = Clock::SteadyTimestampNs() / 1'000'000;
        } else if (contacts.empty())
            return;
        touch_time =
            std::max(touch_time, touch_start + static_cast<std::uint64_t>(std::max<std::int64_t>(0, event.elapsed_ms)));
        ++touch_frame;
        if (down) {
            contacts.push_back(changed);
            SendTouch(changed, event.phase);
            return;
        }
        // MotionEvent indices can change when another finger lifts. Keep
        // dispatch in press order and retire only the changed contact.
        for (auto it = contacts.begin(); it != contacts.end(); ++it) {
            const auto sample = std::ranges::find(event.points, it->id, &WebTouchPoint::id);
            if (sample == event.points.end()) continue;
            if (event.phase == WebTouchPhase::up) {
                if (it->id != changed.id) continue;
                SendTouch(*sample, event.phase);
                contacts.erase(it);
                return;
            }
            if (it->x == sample->x && it->y == sample->y && it->pressure == sample->pressure) continue;
            *it = *sample;
            SendTouch(*sample, event.phase);
        }
    }

    void RefreshVisibility() {
        bool shown = visible;
        if (shown && SDL_WasInit(SDL_INIT_VIDEO)) {
            int count{};
            auto windows = SDL_GetWindows(&count);
            if (count) {
                shown = false;
                for (int i = 0; i < count; ++i)
                    if (!(SDL_GetWindowFlags(windows[i]) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED))) shown = true;
            }
            SDL_free(windows);
        }
        if (engine_visible == shown) return;
        engine_visible = shown;
        if (controller) controller->put_IsVisible(shown);
        if (capture) capture->SetVisible(shown);
        if (!shown) {
            contacts.clear();
            std::lock_guard lock(state->mutex);
            state->frame.reset();
            std::erase_if(state->events, [](const auto& event) { return event.type == "frame"; });
        }
    }

    void Drain() {
        while (ready && !closed && !busy && !commands.empty()) {
            auto fn = std::move(commands.front());
            commands.pop_front();
            fn();
        }
    }

    void Close() {
        if (closed) return;
        closed = true;
        adopt_complete = {};
        if (forward) {
            forward->Close();
            forward.reset();
        }
        commands.clear();
        document_request.reset();
        auto pending = std::move(replies);
        for (auto& [_, fn] : pending)
            fn({});
        auto nav = std::move(decisions);
        for (auto& [_, fn] : nav)
            fn(false);
        for (auto& [_, resource] : resources)
            resource.deferral->Complete();
        resources.clear();
        for (auto& [_, child] : children)
            child->Close();
        children.clear();
        if (!contacts.empty()) controller->put_IsVisible(FALSE);
        contacts.clear();
        capture.reset();
        if (controller) controller->Close();
        web.Reset();
        composition.Reset();
        controller.Reset();
        if (carrier) DestroyWindow(carrier);
        carrier = nullptr;
    }

    void Eval(std::string source, std::function<void(std::string)> complete = {}) {
        const std::weak_ptr<Host> weak = shared_from_this();
        web->ExecuteScript(
            Wide(source).c_str(),
            Callback<ICoreWebView2ExecuteScriptCompletedHandler>([weak, complete](HRESULT hr, LPCWSTR result) {
                if (const auto self = weak.lock(); self && !self->closed && complete)
                    complete(SUCCEEDED(hr) ? Utf8(result) : "null");
                return S_OK;
            }).Get());
    }

    void History();
    void Install(std::function<void()> then = {});
    void Start();
    void Bind();
    void Navigate(std::string url, std::string headers = {}, std::optional<std::vector<std::byte>> post = {},
                  bool application = true);
    void ConfirmUnload(std::string url, bool application, std::function<void()> proceed,
                       std::function<void()> cancel = {});
    void Navigation(ICoreWebView2NavigationStartingEventArgs* args);
    void Resource(ICoreWebView2WebResourceRequestedEventArgs* args);
    void Dialog(ICoreWebView2ScriptDialogOpeningEventArgs* args);
    void Message(const std::string& channel, const std::string& body);
};

// Kept identical to the macOS page-world API: native beforeunload requires user
// activation in modern Chromium, whereas API19 prompts on application loads too.
// Generated from the existing macOS literals; no private browser interfaces.
const char* PageShims();

class WindowsWebContent final : public WebContent {
    std::shared_ptr<Host> host_;
    std::shared_ptr<Shared> state_;

    void Run(std::function<void(Host&)> fn) {
        auto host = host_;
        Main([host, fn = std::move(fn)] {
            auto target = host->forward ? host->forward : host;
            if (target->closed) return;
            target->commands.push_back([target, fn] { fn(*target); });
            target->Drain();
        });
    }

public:
    explicit WindowsWebContent(std::shared_ptr<Host> host) : host_(std::move(host)), state_(host_->state) {
        active_web_contents.fetch_add(1, std::memory_order_relaxed);
    }

    ~WindowsWebContent() override {
        {
            std::lock_guard lock(state_->mutex);
            state_->closed = true;
            state_->wake = {};
            state_->events.clear();
            state_->frame.reset();
        }
        auto host = std::move(host_);
        Main([host] { host->Close(); });
        active_web_contents.fetch_sub(1, std::memory_order_relaxed);
    }

    void Load(std::string url, std::string headers, std::optional<std::vector<std::byte>> post) override {
        Run([url = std::move(url), headers = std::move(headers), post = std::move(post)](Host& h) {
            h.Navigate(url, headers, post);
        });
    }

    void LoadData(std::string base, std::vector<std::byte> data, std::string mime, std::string encoding) override {
        Run([base = std::move(base), data = std::move(data), mime = std::move(mime),
             encoding = std::move(encoding)](Host& h) {
            h.inline_data = std::make_tuple(base, data, mime, encoding);
            h.Navigate(base);
        });
    }

    void Script(std::string source, std::string id) override {
        Run([source = std::move(source), id = std::move(id)](Host& h) {
            Trace("script started " + id);
            h.busy = true;
            auto self = h.shared_from_this();
            h.Eval("(()=>{try{let r=(0,eval)(" + Quote(source) +
                       ");return JSON.stringify(r)||'null'}catch(e){return 'null'}})()",
                   [self, id](std::string result) {
                       Trace("script completed " + id);
                       auto json = Parse(result);
                       if (!id.empty()) self->state->Event("script", id, json ? String(json->Root()) : "null");
                       self->busy = false;
                       self->Drain();
                   });
        });
    }

    void Configure(int width, int height, float density, bool visible, bool javascript, std::string agent,
                   std::string script) override {
        if (width < 1 || height < 1 || width > 4096 || height > 4096 || !std::isfinite(density) || density <= 0) return;
        Run([=](Host& h) {
            h.width = width;
            h.height = height;
            h.density = density;
            h.visible = visible;
            ComPtr<ICoreWebView2Controller3> c3;
            Check(h.controller.As(&c3));
            c3->put_ShouldDetectMonitorScaleChanges(FALSE);
            c3->put_RasterizationScale(density);
            h.controller->put_Bounds({0, 0, width, height});
            h.capture->Resize(width, height);
            h.RefreshVisibility();
            ComPtr<ICoreWebView2Settings> settings;
            h.web->get_Settings(&settings);
            settings->put_IsScriptEnabled(javascript);
            ComPtr<ICoreWebView2Settings2> s2;
            if (SUCCEEDED(settings.As(&s2))) s2->put_UserAgent(Wide(agent).c_str());
            h.document_script = script;
            h.busy = true;
            auto self = h.shared_from_this();
            h.Install([self] {
                if (auto complete = std::move(self->adopt_complete)) complete();
                self->busy = false;
                self->Drain();
            });
        });
    }

    void SetEventWake(std::function<void()> wake) override {
        std::lock_guard lock(state_->mutex);
        state_->wake = std::move(wake);
        if (!state_->events.empty() && state_->wake) state_->wake();
    }

    void Reply(std::string id, std::optional<std::string> value) override {
        auto root = host_;
        Main([root, id, value = std::move(value)] {
            auto host = root->forward ? root->forward : root;
            const auto it = host->replies.find(id);
            if (it == host->replies.end()) return;
            auto fn = std::move(it->second);
            host->replies.erase(it);
            fn(value);
        });
    }

    void NavigationDecision(std::string id, bool allow) override {
        auto root = host_;
        Main([root, id, allow] {
            auto host = root->forward ? root->forward : root;
            const auto it = host->decisions.find(id);
            if (it == host->decisions.end()) return;
            auto fn = std::move(it->second);
            host->decisions.erase(it);
            fn(allow);
        });
    }

    void Resource(std::string id, std::string mime, std::string encoding,
                  std::optional<std::vector<std::byte>> data) override {
        auto root = host_;
        Main([root, id, mime, encoding, data = std::move(data)] {
            auto host = root->forward ? root->forward : root;
            auto it = host->resources.find(id);
            if (it == host->resources.end()) return;
            auto request = std::move(it->second);
            host->resources.erase(it);
            ComPtr<ICoreWebView2WebResourceResponse> response;
            const auto stream = data ? Stream(*data) : ComPtr<IStream>{};
            std::string fields = "Content-Type: " + mime + (encoding.empty() ? "" : "; charset=" + encoding);
            if (fields.find_first_of("\r\n") != fields.npos) fields = "Content-Type: application/octet-stream";
            host->store->environment->env->CreateWebResourceResponse(
                stream.Get(), data ? 200 : 404, data ? L"OK" : L"Not Found", Wide(fields).c_str(), &response);
            request.args->put_Response(response.Get());
            request.deferral->Complete();
        });
    }

    void Navigate(int steps) override {
        Run([steps](Host& h) {
            if (!steps) {
                h.Navigate(h.current_url);
                return;
            }
            const int index = h.history_index + steps;
            if (index < 0 || static_cast<std::size_t>(index) >= h.history_ids.size()) return;
            h.app_navigation = "history";
            h.web->CallDevToolsProtocolMethod(
                L"Page.navigateToHistoryEntry",
                Wide("{\"entryId\":" + std::to_string(h.history_ids[index]) + "}").c_str(), nullptr);
        });
    }

    std::string SessionState() override {
        std::lock_guard lock(state_->mutex);
        return state_->session;
    }

    void RestoreSession(std::string state) override {
        Run([state = std::move(state)](Host& h) {
            auto data = Parse(state);
            if (!data || String(Member(data->Root(), "type")) != "ogplay-webview2-v1") {
                h.state->Event("error", "-1", {}, "Invalid WebView2 session state");
                return;
            }
            h.state->Event("degraded", {}, "WebView.historyRestoreCurrentEntry");
            h.Navigate(String(Member(data->Root(), "url")));
        });
    }

    void Pause(bool paused) override {
        Run([paused](Host& host) {
            host.paused = paused;
            if (paused) host.CancelTouch();
            host.Eval(std::string("window.__ogplayPause&&window.__ogplayPause(") + (paused ? "true)" : "false)"));
        });
    }

    void DataCommand(std::string command, std::string id) override {
        Run([command = std::move(command), id = std::move(id)](Host& h) {
            if (command == "proxySslCancel")
                h.auth_error = -11;
            else if (command == "pinchZoom")
                h.pinch_enabled = id == "true";
            else if (command == "multipleWindows")
                h.multiple_windows = id == "true";
            else if (command == "archive") {
                h.state->Event("archive", id, "");
                h.state->Event("degraded", {}, "WebView.webArchive");
            } else if (command == "freeMemory") {
                std::lock_guard lock(h.state->mutex);
                h.state->frame.reset();
            } else if (command == "clearSsl") {
                ComPtr<ICoreWebView2_14> w14;
                if (SUCCEEDED(h.web.As(&w14))) w14->ClearServerCertificateErrorActions(nullptr);
            } else if (command == "clearCache" || command == "clearMemoryCache") {
                h.web->CallDevToolsProtocolMethod(L"Network.clearBrowserCache", L"{}", nullptr);
            }
        });
    }

    void Background(std::uint32_t argb) override {
        Run([argb](Host& h) {
            ComPtr<ICoreWebView2Controller2> c2;
            if (SUCCEEDED(h.controller.As(&c2)))
                c2->put_DefaultBackgroundColor({static_cast<BYTE>(argb >> 24U), static_cast<BYTE>(argb >> 16U),
                                                static_cast<BYTE>(argb >> 8U), static_cast<BYTE>(argb)});
        });
    }

    void Stop() override {
        Run([](Host& h) { h.web->Stop(); });
    }

    bool SupportsTouch() const override { return true; }

    void Touch(const WebTouchEvent& event) override {
        Run([event](Host& host) { host.Touch(event); });
    }

    void Pointer(int action, float x, float y) override {
        Run([=](Host& h) {
            const auto kind = action == 0   ? COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN
                              : action == 1 ? COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP
                                            : COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
            h.composition->SendMouseInput(kind,
                                          action == 1 ? COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE
                                                      : COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_LEFT_BUTTON,
                                          0, {static_cast<LONG>(x), static_cast<LONG>(y)});
        });
    }

    void Focus(bool focus) override {
        Run([=](Host& h) {
            if (focus) h.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        });
    }

    void AdoptWindow(WebContent& opener, std::string id) override;

    std::optional<WebContentEvent> Poll() override {
        std::lock_guard lock(state_->mutex);
        if (state_->events.empty()) return {};
        auto event = std::move(state_->events.front());
        state_->events.pop_front();
        return event;
    }

    std::optional<WebContentFrame> TakeFrame() override {
        std::lock_guard lock(state_->mutex);
        auto frame = std::move(state_->frame);
        state_->frame.reset();
        return frame;
    }

    void RecycleFrame(WebContentFrame frame) override {
        auto root = host_;
        auto owned = std::make_shared<WebContentFrame>(std::move(frame));
        Main([root, owned] {
            auto host = root->forward ? root->forward : root;
            if (!host->closed && host->capture) host->capture->Recycle(std::move(*owned));
        });
    }
};

void Store::Command(std::string operation, std::string url, std::string value,
                    std::function<void(std::string)> complete) {
    const auto self = shared_from_this();
    Main([self, operation, url, value, complete] {
        self->Ready([self, operation, url, value, complete] {
            if (self->failed) {
                complete("unavailable");
                return;
            }
            if (operation == "available") {
                complete("true");
                return;
            }
            if (operation == "accept" || operation == "origins") {
                complete("unsupported");
                return;
            }
            if (operation == "clearStorage") {
                ComPtr<ICoreWebView2_13> w13;
                ComPtr<ICoreWebView2Profile> profile;
                ComPtr<ICoreWebView2Profile2> p2;
                if (FAILED(self->web.As(&w13)) || FAILED(w13->get_Profile(&profile)) || FAILED(profile.As(&p2))) {
                    complete("unsupported");
                    return;
                }
                p2->ClearBrowsingData(COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_DOM_STORAGE,
                                      Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>([complete](HRESULT) {
                                          complete("");
                                          return S_OK;
                                      }).Get());
                return;
            }
            if (operation == "set") {
                auto target = Wide(url.find("://") == url.npos ? "http://" + url : url);
                URL_COMPONENTS parts{};
                parts.dwStructSize = sizeof(parts);
                parts.dwHostNameLength = parts.dwUrlPathLength = static_cast<DWORD>(-1);
                if (!WinHttpCrackUrl(target.c_str(), 0, 0, &parts)) {
                    complete("");
                    return;
                }
                std::string host = Utf8(std::wstring(parts.lpszHostName, parts.dwHostNameLength).c_str());
                std::string path = Utf8(std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength).c_str());
                const auto slash = path.rfind('/');
                path = slash == path.npos || !slash ? "/" : path.substr(0, slash);
                std::vector<std::string> fields;
                for (std::size_t start = 0; start <= value.size();) {
                    const auto end = value.find(';', start);
                    auto field = value.substr(start, end == value.npos ? end : end - start);
                    const auto first = field.find_first_not_of(" \t"), last = field.find_last_not_of(" \t");
                    fields.push_back(first == field.npos ? "" : field.substr(first, last - first + 1));
                    if (end == value.npos) break;
                    start = end + 1;
                }
                const auto equal = fields.front().find('=');
                if (equal == std::string::npos || !equal) {
                    complete("");
                    return;
                }
                const auto name = fields.front().substr(0, equal), contents = fields.front().substr(equal + 1);
                bool secure{}, http_only{};
                std::optional<double> expires;
                for (std::size_t i = 1; i < fields.size(); ++i) {
                    const auto eq = fields[i].find('=');
                    auto key = fields[i].substr(0, eq);
                    for (auto& c : key)
                        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                    const auto item = eq == std::string::npos ? "" : fields[i].substr(eq + 1);
                    if (key == "domain") {
                        std::string domain = item;
                        if (domain.starts_with('.')) domain.erase(0, 1);
                        if (host != domain && !host.ends_with("." + domain)) {
                            complete("");
                            return;
                        }
                        host = "." + domain;
                    } else if (key == "path" && item.starts_with('/'))
                        path = item;
                    else if (key == "secure")
                        secure = true;
                    else if (key == "httponly")
                        http_only = true;
                    else if (key == "max-age") {
                        std::int64_t seconds{};
                        auto parsed = std::from_chars(item.data(), item.data() + item.size(), seconds);
                        if (parsed.ec == std::errc{})
                            expires = Clock::HostUnixTimeMillis() / 1000.0 + static_cast<double>(seconds);
                    } else if (key == "expires" && !expires) {
                        SYSTEMTIME date{};
                        FILETIME time{};
                        if (WinHttpTimeToSystemTime(Wide(item).c_str(), &date) && SystemTimeToFileTime(&date, &time)) {
                            ULARGE_INTEGER n{};
                            n.LowPart = time.dwLowDateTime;
                            n.HighPart = time.dwHighDateTime;
                            expires = static_cast<double>(n.QuadPart / 10000000ULL) - 11644473600.0;
                        }
                    }
                }
                ComPtr<ICoreWebView2Cookie> cookie;
                if (SUCCEEDED(self->cookies->CreateCookie(Wide(name).c_str(), Wide(contents).c_str(),
                                                          Wide(host).c_str(), Wide(path).c_str(), &cookie))) {
                    cookie->put_IsSecure(secure);
                    cookie->put_IsHttpOnly(http_only);
                    if (expires) cookie->put_Expires(*expires);
                    self->cookies->AddOrUpdateCookie(cookie.Get());
                }
                complete("");
                return;
            }
            auto hr = self->cookies->GetCookies(
                operation == "get" ? Wide(url).c_str() : L"",
                Callback<ICoreWebView2GetCookiesCompletedHandler>([self, operation, complete](
                                                                      HRESULT result, ICoreWebView2CookieList* list) {
                    if (FAILED(result) || !list) {
                        complete("");
                        return S_OK;
                    }
                    UINT count{};
                    list->get_Count(&count);
                    std::vector<std::pair<std::size_t, std::string>> values;
                    for (UINT i = 0; i < count; ++i) {
                        ComPtr<ICoreWebView2Cookie> cookie;
                        list->GetValueAtIndex(i, &cookie);
                        if (operation == "get" || operation == "has") {
                            auto path = ReadText([&](LPWSTR* out) { return cookie->get_Path(out); });
                            auto name = ReadText([&](LPWSTR* out) { return cookie->get_Name(out); });
                            auto value = ReadText([&](LPWSTR* out) { return cookie->get_Value(out); });
                            values.emplace_back(path.size(), name + "=" + value);
                        } else {
                            BOOL session{};
                            cookie->get_IsSession(&session);
                            if (operation == "removeAll" || (operation == "removeSession" && session))
                                self->cookies->DeleteCookie(cookie.Get());
                        }
                    }
                    if (operation == "has") {
                        complete(count ? "true" : "false");
                        return S_OK;
                    }
                    std::stable_sort(values.begin(), values.end(),
                                     [](const auto& a, const auto& b) { return a.first > b.first; });
                    std::string out;
                    for (const auto& [_, value] : values) {
                        if (!out.empty()) out += "; ";
                        out += value;
                    }
                    if (operation != "get" && operation != "has") {
                        // Cookie mutations have no completion API. Read back
                        // through the network service before releasing guest.
                        self->cookies->GetCookies(
                            L"",
                            Callback<ICoreWebView2GetCookiesCompletedHandler>([complete](HRESULT,
                                                                                         ICoreWebView2CookieList*) {
                                Main([complete] { complete(""); });
                                return S_OK;
                            }).Get());
                    } else
                        complete(out);
                    return S_OK;
                }).Get());
            if (FAILED(hr)) complete("");
        });
    });
}

void Host::Install(std::function<void()> then) {
    if (!script_id.empty()) web->RemoveScriptToExecuteOnDocumentCreated(Wide(script_id).c_str());
    std::string source =
        "(()=>{const post=(channel,body)=>chrome.webview.postMessage(JSON.stringify({channel,body}));"
        "window.webkit={messageHandlers:{interaction:{postMessage:v=>post('interaction',v)},storage:{postMessage:v=>post('storage',v)}}};})();";
    source += PageShims();
    // Observe actual dispatched contacts. The next task sees preventDefault
    // even when a page listener stops propagation. Screen distances do not
    // change when the controller applies the preceding zoom.
    source += R"JS((()=>{
        let distance=0,blocked=false;
        const queue=[],channel=new MessageChannel();
        channel.port1.onmessage=()=>{
            const e=queue.shift();
            if(e.type==='touchstart' && e.touches.length===1) blocked=false;
            if(e.defaultPrevented) blocked=true;
            const [a,b]=e.touches;
            const next=e.touches.length===2?Math.hypot(a.screenX-b.screenX,a.screenY-b.screenY):0;
            if(!blocked && e.type==='touchmove' && distance && next && next!==distance)
                window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'pinch',ratio:next/distance}));
            distance=next;
        };
        for(const type of ['touchstart','touchmove','touchend','touchcancel'])
            addEventListener(type,e=>{if(e.isTrusted){queue.push(e);channel.port2.postMessage(0)}},{capture:true,passive:true});
    })();)JS";
    source +=
        "Object.defineProperty(window,'devicePixelRatio',{configurable:true,get:()=>" + std::to_string(density) + "});";
    source +=
        "window.__ogplayFirstOrigin=true;" + document_script +
        ";(()=>{const open=window.open.bind(window);window.open=(url,...args)=>open(typeof url==='string'?url.replace(/^(?:file|ogfile):\\/\\/\\//,'ogfile://guest/'):url,...args)})();";
    const auto self = shared_from_this();
    web->AddScriptToExecuteOnDocumentCreated(
        Wide(source).c_str(),
        Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>([self, then](HRESULT, LPCWSTR id) {
            if (!self->closed) {
                self->script_id = Utf8(id);
                if (then) then();
            }
            return S_OK;
        }).Get());
}

void Host::Start() {
    const auto self = shared_from_this();
    store->Ready([self] {
        if (self->closed) return;
        if (self->store->failed) {
            self->initialized = -1;
            self->state->Event("unavailable");
            return;
        }
        self->carrier = Carrier();
        ComPtr<ICoreWebView2Environment10> e10;
        if (!self->carrier || FAILED(self->store->environment->env.As(&e10))) {
            self->initialized = -1;
            self->state->Event("unavailable");
            return;
        }
        ComPtr<ICoreWebView2ControllerOptions> options;
        e10->CreateCoreWebView2ControllerOptions(&options);
        options->put_ProfileName(Wide(self->store->profile).c_str());
        options->put_IsInPrivateModeEnabled(self->store->private_profile);
        const auto hr = e10->CreateCoreWebView2CompositionControllerWithOptions(
            self->carrier, options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                [self](HRESULT result, ICoreWebView2CompositionController* c) {
                    if (self->closed) {
                        if (c) {
                            ComPtr<ICoreWebView2Controller> controller;
                            c->QueryInterface(IID_PPV_ARGS(&controller));
                            if (controller) controller->Close();
                        }
                        return S_OK;
                    }
                    if (FAILED(result) || !c) {
                        self->initialized = -1;
                        self->state->Event("unavailable");
                        return S_OK;
                    }
                    try {
                        self->composition = c;
                        Check(c->QueryInterface(IID_PPV_ARGS(&self->controller)));
                        self->controller->get_CoreWebView2(&self->web);
                        const std::weak_ptr<Host> weak = self;
                        auto route = self->frame_route;
                        self->capture =
                            windows::CreateWebContentCapture(self->carrier, c, [route](WebContentFrame frame) {
                                const auto state = route->load();
                                std::lock_guard lock(state->mutex);
                                if (state->closed) return;
                                const bool pending = state->frame.has_value();
                                state->frame = std::move(frame);
                                if (pending) return;
                                const bool notify = state->events.empty();
                                state->events.push_back({"frame", {}, {}, {}});
                                if (notify && state->wake) state->wake();
                            });
                        self->Bind();
                        self->ready = true;
                        self->initialized = 1;
                        self->Drain();
                    } catch (const winrt::hresult_error& error) {
                        Trace("capture initialization failed " + std::to_string(error.code().value));
                        self->initialized = -1;
                        self->state->Event("unavailable");
                        self->Close();
                    } catch (...) {
                        self->initialized = -1;
                        self->state->Event("unavailable");
                        self->Close();
                    }
                    return S_OK;
                })
                .Get());
        if (FAILED(hr)) {
            self->initialized = -1;
            self->state->Event("unavailable");
        }
    });
}

void Host::History() {
    const std::weak_ptr<Host> weak = shared_from_this();
    web->CallDevToolsProtocolMethod(
        L"Page.getNavigationHistory", L"{}",
        Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([weak](HRESULT hr, LPCWSTR text) {
            const auto self = weak.lock();
            if (!self || self->closed || FAILED(hr)) return S_OK;
            auto doc = Parse(Utf8(text));
            if (!doc) return S_OK;
            const auto entries = Member(doc->Root(), "entries");
            self->history_index = static_cast<int>(Member(doc->Root(), "currentIndex").Integer().value_or(0));
            JsonWriter writer;
            auto list = writer.Array();
            self->history_ids.clear();
            for (std::size_t i = 0; i < entries.Size(); ++i) {
                auto entry = entries.Element(i).value_or(JsonValue{});
                const auto url = GuestUrl(String(Member(entry, "url")));
                auto item = writer.Array();
                writer.Append(item, writer.String(url));
                writer.Append(item, writer.String(String(Member(entry, "title"))));
                writer.Append(list, item);
                self->history_ids.push_back(static_cast<int>(Member(entry, "id").Integer().value_or(0)));
            }
            self->state->Event("history", std::to_string(self->history_index), writer.Serialize(list));
            JsonWriter session;
            auto root = session.Object();
            session.AddString(root, "type", "ogplay-webview2-v1");
            session.AddString(root, "url", self->current_url);
            {
                std::lock_guard lock(self->state->mutex);
                self->state->session = session.Serialize(root);
            }
            return S_OK;
        }).Get());
}

void Host::Navigate(std::string url, std::string headers, std::optional<std::vector<std::byte>> post,
                    bool application) {
    const auto self = shared_from_this();
    const auto target = HostUrl(url);
    auth_error = 0;
    auto navigate = [self, target, headers, post] {
        if (self->closed) return;
        self->app_navigation = target;
        self->pending_url = target;
        ComPtr<ICoreWebView2WebResourceRequest> request;
        const auto stream = post ? Stream(*post) : ComPtr<IStream>{};
        std::string fields = headers;
        if (post && fields.find("Content-Type:") == fields.npos)
            fields += "\r\nContent-Type: application/x-www-form-urlencoded";
        ComPtr<ICoreWebView2Environment2> e2;
        self->store->environment->env.As(&e2);
        e2->CreateWebResourceRequest(Wide(target).c_str(), post ? L"POST" : L"GET", stream.Get(), Wide(fields).c_str(),
                                     &request);
        ComPtr<ICoreWebView2_2> w2;
        self->web.As(&w2);
        if (request) w2->NavigateWithWebResourceRequest(request.Get());
    };
    const auto hash = target.find('#');
    const bool fragment =
        hash != target.npos && target.substr(0, hash) == HostUrl(current_url).substr(0, HostUrl(current_url).find('#'));
    if (current_url.empty() || fragment) {
        navigate();
        return;
    }
    ConfirmUnload(url, application, navigate);
}

void Host::ConfirmUnload(std::string url, bool application, std::function<void()> proceed,
                         std::function<void()> cancel) {
    const auto self = shared_from_this();
    Eval("window.__ogplayUnload?window.__ogplayUnload():null",
         [self, proceed, cancel, url, application](std::string value) {
             auto result = Parse(value);
             if (!result || !result->Root().IsString()) {
                 proceed();
                 return;
             }
             const auto key = self->Key();
             self->replies[key] = [self, proceed, cancel, url](std::optional<std::string> reply) {
                 if (reply)
                     proceed();
                 else {
                     self->Eval("window.__ogplayUnload&&window.__ogplayUnload(false)");
                     self->state->Event("unload-cancelled", {}, url);
                     if (cancel) cancel();
                 }
             };
             self->state->Event("beforeunload", key, String(result->Root()), application ? url : self->current_url);
         });
}

void Host::Navigation(ICoreWebView2NavigationStartingEventArgs* args) {
    const auto raw = ReadText([&](LPWSTR* text) { return args->get_Uri(text); });
    const auto url = GuestUrl(raw);
    const bool remote = raw.starts_with("http:") || raw.starts_with("https:") || raw.starts_with("ftp:");
    const bool local_inline = inline_data && HostUrl(std::get<0>(*inline_data)) == raw;
    UINT64 navigation{};
    args->get_NavigationId(&navigation);
    if ((raw.starts_with("file:") && app_navigation == raw) || (remote && !network && !local_inline)) {
        args->put_Cancel(TRUE);
        state->Event("started", {}, url);
        state->Event("error", raw.starts_with("file:") ? "-14" : "-2", url, "net::ERR_NAME_NOT_RESOLVED");
        state->Event("finished", {}, url);
        return;
    }
    if (app_navigation == raw || app_navigation == "history" || (auth_retry && raw == pending_url) ||
        (navigation && navigation == allowed_navigation) || raw == "about:blank" || raw.starts_with("data:")) {
        allowed_navigation = navigation;
        auth_retry = false;
        app_navigation.clear();
        state->Event("started", {}, url);
        state->Event("progress", "0");
        return;
    }
    // Keep the original request (including POST data). ResourceRequested has a
    // public deferral and runs before any network egress. API19 does not call
    // shouldOverrideUrlLoading for POST navigations.
    if (raw.starts_with("http:") || raw.starts_with("https:") || raw.starts_with("ogfile:") ||
        raw.starts_with("ogcontent:")) {
        document_request = std::pair{raw, navigation};
        return;
    }
    // Non-resource schemes still need cancellation before returning.
    args->put_Cancel(TRUE);
    const auto key = Key();
    const auto self = shared_from_this();
    decisions[key] = [self, url](bool allow) {
        if (allow && !self->closed) {
            const auto local = url.starts_with("file:")      ? "ogfile:" + url.substr(5)
                               : url.starts_with("content:") ? "ogcontent:" + url.substr(8)
                                                             : url;
            self->Navigate(local, {}, {}, false);
        }
    };
    state->Event("navigation", key, url, "main");
}

void Host::Resource(ICoreWebView2WebResourceRequestedEventArgs* args) {
    ComPtr<ICoreWebView2WebResourceRequest> request;
    args->get_Request(&request);
    const auto raw = ReadText([&](LPWSTR* text) { return request->get_Uri(text); });
    if (document_request && document_request->first == raw) {
        const auto navigation = document_request->second;
        document_request.reset();
        const auto self = shared_from_this();
        const auto started = [self, raw, navigation] {
            self->allowed_navigation = navigation;
            self->pending_url = raw;
            self->state->Event("started", {}, GuestUrl(raw));
            self->state->Event("progress", "0");
        };
        const auto method = ReadText([&](LPWSTR* text) { return request->get_Method(text); });
        if (method == "POST")
            started();
        else {
            ComPtr<ICoreWebView2WebResourceRequestedEventArgs> saved = args;
            ComPtr<ICoreWebView2Deferral> held;
            args->GetDeferral(&held);
            const auto key = Key();
            decisions[key] = [self, saved, held, raw, navigation](bool allow) {
                self->denied_navigation = navigation;
                ComPtr<ICoreWebView2WebResourceResponse> blocked;
                self->store->environment->env->CreateWebResourceResponse(nullptr, 403, L"Blocked", L"", &blocked);
                saved->put_Response(blocked.Get());
                if (!self->closed) self->web->Stop();
                held->Complete();
                // The renderer cannot execute the unload probe while its
                // resource deferral is pending. Cancel first, then replay GET
                // through the ordinary asynchronous beforeunload path.
                if (allow && !self->closed)
                    Main([self, raw] {
                        if (!self->closed) self->Navigate(raw, {}, {}, false);
                    });
            };
            state->Event("navigation", key, GuestUrl(raw), "main");
            return;
        }
    }
    auto response = [&](const std::vector<std::byte>* data, const std::string& mime, int status) {
        auto stream = data ? Stream(*data) : ComPtr<IStream>{};
        ComPtr<ICoreWebView2WebResourceResponse> reply;
        store->environment->env->CreateWebResourceResponse(stream.Get(), status, status == 200 ? L"OK" : L"Blocked",
                                                           Wide("Content-Type: " + mime).c_str(), &reply);
        args->put_Response(reply.Get());
    };
    if (inline_data && HostUrl(std::get<0>(*inline_data)) == raw) {
        response(&std::get<1>(*inline_data), std::get<2>(*inline_data) + "; charset=" + std::get<3>(*inline_data), 200);
        return;
    }
    if (raw.starts_with("file:") ||
        (!network && (raw.starts_with("http:") || raw.starts_with("https:") || raw.starts_with("ftp:")))) {
        response(nullptr, "text/plain", 403);
        return;
    }
    if (!raw.starts_with("ogfile:") && !raw.starts_with("ogcontent:")) return;
    const auto key = Key();
    ResourceRequest resource;
    resource.args = args;
    args->GetDeferral(&resource.deferral);
    resources.emplace(key, std::move(resource));
    state->Event("resource", key, GuestUrl(raw));
}

void Host::Dialog(ICoreWebView2ScriptDialogOpeningEventArgs* args) {
    Trace("script dialog");
    const auto message = ReadText([&](LPWSTR* text) { return args->get_Message(text); });
    const auto initial = ReadText([&](LPWSTR* text) { return args->get_DefaultText(text); });
    COREWEBVIEW2_SCRIPT_DIALOG_KIND kind{};
    args->get_Kind(&kind);
    ComPtr<ICoreWebView2Deferral> deferral;
    args->GetDeferral(&deferral);
    ComPtr<ICoreWebView2ScriptDialogOpeningEventArgs> saved = args;
    const auto key = Key();
    replies[key] = [saved, deferral, kind](std::optional<std::string> reply) {
        if (reply || kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT) {
            if (reply && kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT) saved->put_ResultText(Wide(*reply).c_str());
            saved->Accept();
        }
        deferral->Complete();
    };
    if (message == "__ogplay_java_bridge__")
        state->Event("bridge", key, initial);
    else if (message == "__ogplay_storage_seed__") {
        auto uri = ReadText([&](LPWSTR* text) { return args->get_Uri(text); });
        const auto start = uri.find("://");
        state->Event("storage-seed", key,
                     GuestUrl(uri.substr(0, start == uri.npos ? uri.size() : uri.find('/', start + 3))));
    } else if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD || message == "__ogplay_form_beforeunload__")
        state->Event("beforeunload", key, message == "__ogplay_form_beforeunload__" ? initial : message, current_url);
    else if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT) {
        JsonWriter w;
        auto list = w.Array();
        w.Append(list, w.String(message));
        w.Append(list, w.String(initial));
        state->Event("dialog", key, w.Serialize(list), "3");
    } else
        state->Event("dialog", key, message, kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT ? "1" : "2");
}

void Host::Message(const std::string& channel, const std::string& body) {
    if (channel == "interaction") {
        auto data = Parse(body);
        if (data) {
            const auto type = String(Member(data->Root(), "type"));
            if (type == "pinch" && !pinch_enabled) return;
            if (type == "zoom" || type == "pinch" || type == "layout") {
                if (type == "layout") {
                    if (Member(data->Root(), "wide").Bool().value_or(false)) {
                        const auto meta = String(Member(data->Root(), "meta"));
                        std::smatch match;
                        const std::regex width_pattern("(?:^|[,; ])width\\s*=\\s*([0-9]+|device-width)",
                                                       std::regex::icase);
                        double viewport = 980;
                        const bool matched = std::regex_search(meta, match, width_pattern);
                        if (matched) viewport = match[1] == "device-width" ? width / density : std::stod(match[1]);
                        if (matched || Member(data->Root(), "overview").Bool().value_or(false))
                            zoom = (width / density) / std::max(1.0, viewport);
                        if (std::regex_search(meta, match,
                                              std::regex("initial-scale\\s*=\\s*([0-9.]+)", std::regex::icase))) {
                            try {
                                zoom = std::stod(match[1]);
                            } catch (const std::exception&) {
                            }
                        }
                    }
                    const auto initial = Member(data->Root(), "initial").Number().value_or(0);
                    if (initial > 0) zoom = initial / 100;
                } else
                    zoom = type == "zoom" ? Member(data->Root(), "scale").Number().value_or(zoom)
                                          : zoom * Member(data->Root(), "ratio").Number().value_or(1);
                zoom = std::clamp(zoom, .05, 5.0);
                controller->put_ZoomFactor(zoom);
                state->Event("interaction", {}, "{\"type\":\"scale\",\"value\":" + std::to_string(zoom) + "}");
            }
        }
        state->Event("interaction", {}, body);
    } else if (channel == "storage")
        state->Event("storage", {}, body);
}

void Host::Bind() {
    static std::vector<std::weak_ptr<Host>> hosts;
    hosts.emplace_back(shared_from_this());
    static bool watching{};
    if (!watching && SDL_WasInit(SDL_INIT_EVENTS)) {
        watching = SDL_AddEventWatch(
            [](void*, SDL_Event* event) {
                if (event->type == SDL_EVENT_WINDOW_MINIMIZED || event->type == SDL_EVENT_WINDOW_RESTORED ||
                    event->type == SDL_EVENT_WINDOW_SHOWN || event->type == SDL_EVENT_WINDOW_HIDDEN) {
                    Main([] {
                        for (auto it = hosts.begin(); it != hosts.end();) {
                            if (const auto host = it->lock(); host && !host->closed) {
                                host->RefreshVisibility();
                                ++it;
                            } else
                                it = hosts.erase(it);
                        }
                    });
                }
                return true;
            },
            nullptr);
    }
    ComPtr<ICoreWebView2Settings> settings;
    web->get_Settings(&settings);
    settings->put_AreDefaultScriptDialogsEnabled(FALSE);
    settings->put_AreDevToolsEnabled(FALSE);
    settings->put_AreDefaultContextMenusEnabled(FALSE);
    ComPtr<ICoreWebView2Settings6> gestures;
    Check(settings.As(&gestures));
    Check(gestures->put_IsSwipeNavigationEnabled(FALSE));
    Check(gestures->put_IsPinchZoomEnabled(FALSE));
    settings->put_IsStatusBarEnabled(FALSE);
    web->CallDevToolsProtocolMethod(L"Emulation.setFocusEmulationEnabled", L"{\"enabled\":true}", nullptr);
    EventRegistrationToken token{};
    const std::weak_ptr<Host> weak = shared_from_this();
    web->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>([weak](ICoreWebView2*,
                                                                     ICoreWebView2NavigationStartingEventArgs* args) {
            if (auto self = weak.lock(); self && !self->closed)
                self->Navigation(args);
            else
                args->put_Cancel(TRUE);
            return S_OK;
        }).Get(),
        &token);
    web->add_NavigationCompleted(
        Callback<ICoreWebView2NavigationCompletedEventHandler>([weak](ICoreWebView2*,
                                                                      ICoreWebView2NavigationCompletedEventArgs* args) {
            if (auto self = weak.lock(); self && !self->closed) {
                UINT64 navigation{};
                args->get_NavigationId(&navigation);
                if (navigation && navigation == self->denied_navigation) return S_OK;
                BOOL success{};
                COREWEBVIEW2_WEB_ERROR_STATUS error{};
                args->get_IsSuccess(&success);
                args->get_WebErrorStatus(&error);
                Trace("navigation status " + std::to_string(error));
                // WebView2 reports the provisional 401/407 navigation before it
                // raises BasicAuthenticationRequested and retries the same ID.
                if (!success && (error == COREWEBVIEW2_WEB_ERROR_STATUS_VALID_PROXY_AUTHENTICATION_REQUIRED ||
                                 error == COREWEBVIEW2_WEB_ERROR_STATUS_VALID_AUTHENTICATION_CREDENTIALS_REQUIRED))
                    return S_OK;
                if (!success && error == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) return S_OK;
                self->current_url = GuestUrl(ReadText([&](LPWSTR* out) { return self->web->get_Source(out); }));
                if (!success)
                    self->state->Event("error",
                                       self->auth_error ? std::to_string(self->auth_error)
                                       : error == COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED ? "-2"
                                                                                                       : "-6",
                                       self->current_url, "WebView2 navigation failed");
                self->History();
                self->state->Event("title", {},
                                   ReadText([&](LPWSTR* out) { return self->web->get_DocumentTitle(out); }));
                self->state->Event("progress", "100");
                self->state->Event("finished", {}, self->current_url);
            }
            return S_OK;
        }).Get(),
        &token);
    web->add_DocumentTitleChanged(
        Callback<ICoreWebView2DocumentTitleChangedEventHandler>([weak](ICoreWebView2*, IUnknown*) {
            if (auto self = weak.lock(); self && !self->closed)
                self->state->Event("title", {},
                                   ReadText([&](LPWSTR* out) { return self->web->get_DocumentTitle(out); }));
            return S_OK;
        }).Get(),
        &token);
    web->add_HistoryChanged(Callback<ICoreWebView2HistoryChangedEventHandler>([weak](ICoreWebView2*, IUnknown*) {
                                if (auto self = weak.lock(); self && !self->closed) self->History();
                                return S_OK;
                            }).Get(),
                            &token);
    web->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    web->add_WebResourceRequested(
        Callback<ICoreWebView2WebResourceRequestedEventHandler>([weak](
                                                                    ICoreWebView2*,
                                                                    ICoreWebView2WebResourceRequestedEventArgs* args) {
            if (auto self = weak.lock(); self && !self->closed) self->Resource(args);
            return S_OK;
        }).Get(),
        &token);
    web->add_ScriptDialogOpening(
        Callback<ICoreWebView2ScriptDialogOpeningEventHandler>([weak](ICoreWebView2*,
                                                                      ICoreWebView2ScriptDialogOpeningEventArgs* args) {
            if (auto self = weak.lock(); self && !self->closed) self->Dialog(args);
            return S_OK;
        }).Get(),
        &token);
    web->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>([weak](ICoreWebView2*,
                                                                     ICoreWebView2WebMessageReceivedEventArgs* args) {
            if (auto self = weak.lock(); self && !self->closed) {
                auto body = ReadText([&](LPWSTR* out) { return args->TryGetWebMessageAsString(out); });
                auto data = Parse(body);
                if (data) self->Message(String(Member(data->Root(), "channel")), String(Member(data->Root(), "body")));
            }
            return S_OK;
        }).Get(),
        &token);
    ComPtr<ICoreWebView2_10> w10;
    Check(web.As(&w10));
    w10->add_BasicAuthenticationRequested(
        Callback<ICoreWebView2BasicAuthenticationRequestedEventHandler>(
            [weak](ICoreWebView2*, ICoreWebView2BasicAuthenticationRequestedEventArgs* args) {
                auto self = weak.lock();
                if (!self || self->closed) {
                    args->put_Cancel(TRUE);
                    return S_OK;
                }
                auto uri = ReadText([&](LPWSTR* out) { return args->get_Uri(out); });
                const auto& proxy = self->store->environment->proxy;
                self->auth_retry = true;
                if (uri == "http://127.0.0.1:" + std::to_string(proxy.port) + "/") {
                    ComPtr<ICoreWebView2BasicAuthenticationResponse> response;
                    args->get_Response(&response);
                    response->put_UserName(Wide(proxy.username).c_str());
                    response->put_Password(Wide(proxy.password).c_str());
                    return S_OK;
                }
                ComPtr<ICoreWebView2BasicAuthenticationRequestedEventArgs> saved = args;
                ComPtr<ICoreWebView2Deferral> deferral;
                args->GetDeferral(&deferral);
                const auto key = self->Key();
                self->replies[key] = [saved, deferral](std::optional<std::string> reply) {
                    auto data = reply ? Parse(*reply) : std::optional<JsonDocument>{};
                    if (!data || data->Root().Size() != 2)
                        saved->put_Cancel(TRUE);
                    else {
                        ComPtr<ICoreWebView2BasicAuthenticationResponse> response;
                        saved->get_Response(&response);
                        response->put_UserName(Wide(String(data->Root().Element(0).value_or(JsonValue{}))).c_str());
                        response->put_Password(Wide(String(data->Root().Element(1).value_or(JsonValue{}))).c_str());
                    }
                    deferral->Complete();
                };
                JsonWriter writer;
                auto list = writer.Array();
                writer.Append(list, writer.String(uri));
                writer.Append(list, writer.String(""));
                self->state->Event("auth", key, writer.Serialize(list));
                return S_OK;
            })
            .Get(),
        &token);
    ComPtr<ICoreWebView2_14> w14;
    Check(web.As(&w14));
    w14->add_ServerCertificateErrorDetected(
        Callback<ICoreWebView2ServerCertificateErrorDetectedEventHandler>(
            [weak](ICoreWebView2*, ICoreWebView2ServerCertificateErrorDetectedEventArgs* args) {
                args->put_Action(COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
                if (auto self = weak.lock(); self && !self->closed) {
                    ComPtr<ICoreWebView2Certificate> certificate;
                    args->get_ServerCertificate(&certificate);
                    auto pem = ReadText([&](LPWSTR* out) { return certificate->ToPemEncoding(out); });
                    DWORD size{};
                    if (CryptStringToBinaryA(pem.c_str(), static_cast<DWORD>(pem.size()), CRYPT_STRING_BASE64HEADER,
                                             nullptr, &size, nullptr, nullptr)) {
                        std::vector<std::byte> der(size);
                        if (CryptStringToBinaryA(pem.c_str(), static_cast<DWORD>(pem.size()), CRYPT_STRING_BASE64HEADER,
                                                 reinterpret_cast<BYTE*>(der.data()), &size, nullptr, nullptr) &&
                            der == self->store->environment->proxy.certificate)
                            args->put_Action(COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_ALWAYS_ALLOW);
                    }
                }
                return S_OK;
            })
            .Get(),
        &token);
    web->add_PermissionRequested(
        Callback<ICoreWebView2PermissionRequestedEventHandler>([](ICoreWebView2*,
                                                                  ICoreWebView2PermissionRequestedEventArgs* args) {
            args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            return S_OK;
        }).Get(),
        &token);
    web->add_NewWindowRequested(
        Callback<ICoreWebView2NewWindowRequestedEventHandler>([weak](ICoreWebView2*,
                                                                     ICoreWebView2NewWindowRequestedEventArgs* args) {
            const auto self = weak.lock();
            args->put_Handled(TRUE);
            if (!self || self->closed) return S_OK;
            auto url = GuestUrl(ReadText([&](LPWSTR* out) { return args->get_Uri(out); }));
            if (!self->multiple_windows) {
                self->Navigate(url);
                return S_OK;
            }
            auto child = std::make_shared<Host>();
            child->store = self->store;
            child->network = self->network;
            child->visible = true;
            child->document_script = self->document_script;
            ComPtr<ICoreWebView2NewWindowRequestedEventArgs> saved = args;
            ComPtr<ICoreWebView2Deferral> deferral;
            args->GetDeferral(&deferral);
            const auto key = self->Key();
            self->children[key] = child;
            self->replies[key] = [child, deferral](std::optional<std::string> value) {
                if (!value) {
                    child->Close();
                    deferral->Complete();
                }
            };
            child->app_navigation = HostUrl(url);
            child->pending_url = HostUrl(url);
            child->adopt_complete = [child, saved, deferral] {
                saved->put_NewWindow(child->web.Get());
                deferral->Complete();
            };
            self->state->Event("window", key, url, "true");
            return S_OK;
        }).Get(),
        &token);
    web->add_WindowCloseRequested(
        Callback<ICoreWebView2WindowCloseRequestedEventHandler>([weak](ICoreWebView2*, IUnknown*) {
            if (auto self = weak.lock(); self && !self->closed) self->state->Event("close-window");
            return S_OK;
        }).Get(),
        &token);
    ComPtr<ICoreWebView2_4> w4;
    Check(web.As(&w4));
    w4->add_DownloadStarting(
        Callback<ICoreWebView2DownloadStartingEventHandler>([weak](ICoreWebView2*,
                                                                   ICoreWebView2DownloadStartingEventArgs* args) {
            args->put_Cancel(TRUE);
            args->put_Handled(TRUE);
            if (auto self = weak.lock(); self && !self->closed) {
                ComPtr<ICoreWebView2DownloadOperation> download;
                args->get_DownloadOperation(&download);
                JsonWriter writer;
                auto list = writer.Array();
                writer.Append(list, writer.String(ReadText([&](LPWSTR* out) { return download->get_Uri(out); })));
                writer.Append(list, writer.String(""));
                writer.Append(
                    list, writer.String(ReadText([&](LPWSTR* out) { return download->get_ContentDisposition(out); })));
                writer.Append(list, writer.String(ReadText([&](LPWSTR* out) { return download->get_MimeType(out); })));
                INT64 size{};
                download->get_TotalBytesToReceive(&size);
                writer.Append(list, writer.Integer(size));
                self->state->Event("download", {}, writer.Serialize(list));
            }
            return S_OK;
        }).Get(),
        &token);
}

void WindowsWebContent::AdoptWindow(WebContent& opener, std::string id) {
    auto source = dynamic_cast<WindowsWebContent*>(&opener);
    if (!source) return;
    auto parent = source->host_;
    auto old = host_;
    auto state = state_;
    // Bind the already-created WebView, preserving its actual opener identity.
    Main([parent, old, state, id] {
        const auto it = parent->children.find(id);
        if (it == parent->children.end()) return;
        auto child = it->second;
        parent->children.erase(it);
        parent->replies.erase(id);
        old->Close();
        {
            std::scoped_lock lock(state->mutex, child->state->mutex);
            for (auto& event : child->state->events)
                state->events.push_back(std::move(event));
        }
        child->state = state;
        child->frame_route->store(state);
        old->closed = false;
        old->forward = child;
        child->Start();
        {
            std::lock_guard lock(state->mutex);
            if (!state->events.empty() && state->wake) state->wake();
        }
    });
}

const char* PageShims() {
    return "(()=>{const W=window;if(W.__ogplayUnload)return;"
           "const ET=EventTarget.prototype,add=ET.addEventListener,remove=ET.removeEventListener,list=[];"
           "let own,attr=null,skip=false;for(let o=W;o&&!own;o=Object.getPrototypeOf(o))own=Object.getOwnPropertyDescriptor(o,'onbeforeunload');"
           "const cap=o=>typeof o==='object'&&o!==null?!!o.capture:!!o,fail=x=>setTimeout(()=>{throw x});"
           "ET.addEventListener=function(t,l,o){if(this!==W||t!=='beforeunload')return add.call(this,t,l,o);"
           "if(l&&!list.some(e=>e.l===l&&e.c===cap(o)))list.push({l,c:cap(o),once:!!(o&&typeof o==='object'&&o.once)})};"
           "ET.removeEventListener=function(t,l,o){if(this!==W||t!=='beforeunload')return remove.call(this,t,l,o);"
           "const i=list.findIndex(e=>e.l===l&&e.c===cap(o));if(i>=0)list.splice(i,1)};"
           "try{Object.defineProperty(W,'onbeforeunload',{configurable:true,enumerable:true,get:()=>attr,set:v=>{attr=typeof v==='function'?v:null}})}catch(x){}"
           "const run=()=>{let value=null;const e=new Event('beforeunload',{cancelable:true});"
           "Object.defineProperty(e,'returnValue',{get:()=>value===null?'':value,set:v=>{value=v==null?null:String(v)}});"
           "for(const h of list.slice()){if(h.once)list.splice(list.indexOf(h),1);try{typeof h.l==='function'?h.l.call(W,e):h.l.handleEvent(e)}catch(x){fail(x)}}"
           "let f=attr;if(!f&&own&&own.get)try{f=own.get.call(W)}catch(x){}"
           "if(f)try{const r=f.call(W,e);if(r!=null)value=String(r)}catch(x){fail(x)}return value};"
           "W.__ogplayUnload=probe=>{if(probe===false){skip=false;return null}skip=true;return run()};"
           "add.call(W,'beforeunload',e=>{e.stopImmediatePropagation();skip=false},true);"
           "const canSubmit=f=>{if(f.method.toLowerCase()!=='post'||(f.target&&f.target!=='_self'&&f.target!==W.name))return true;"
           "const value=W.__ogplayUnload();if(value===null)return true;const ok=W.prompt('__ogplay_form_beforeunload__',value)!==null;"
           "if(!ok)W.__ogplayUnload(false);return ok};"
           "const submit=HTMLFormElement.prototype.submit;HTMLFormElement.prototype.submit=function(){if(canSubmit(this))return submit.call(this)};"
           "add.call(W,'submit',e=>{if(e.target instanceof HTMLFormElement&&!canSubmit(e.target))e.preventDefault()},true);"
           "const V=HTMLVideoElement.prototype,E=Element.prototype,post=m=>{try{W.webkit.messageHandlers.interaction.postMessage(JSON.stringify(m))}catch(x){}};"
           "let full=null,saved=null;"
           "const leave=notify=>{const v=full;if(!v)return;full=null;if(saved===null)v.removeAttribute('style');else v.setAttribute('style',saved);"
           "if(notify!==false)post({type:'fullscreen',value:false})};"
           "const enter=v=>{if(W!==W.top){post({type:'fullscreen-unsupported',value:'subframe'});return}if(full===v)return;if(full)leave(false);"
           "full=v;saved=v.getAttribute('style');for(const [k,x] of [['position','fixed'],['left','0'],['top','0'],['width','100vw'],['height','100vh'],"
           "['max-width','none'],['max-height','none'],['margin','0'],['z-index','2147483647'],['background','#000'],['object-fit','contain'],['transform','none']])"
           "v.style.setProperty(k,x,'important');post({type:'fullscreen',value:true})};"
           "for(const n of ['webkitEnterFullscreen','webkitEnterFullScreen'])V[n]=function(){enter(this)};"
           "for(const n of ['webkitExitFullscreen','webkitExitFullScreen'])V[n]=function(){if(full===this)leave()};"
           "Object.defineProperty(V,'webkitDisplayingFullscreen',{configurable:true,get(){return full===this}});"
           "Object.defineProperty(V,'webkitSupportsFullscreen',{configurable:true,get(){return W===W.top}});"
           "for(const n of ['webkitRequestFullscreen','webkitRequestFullScreen'])E[n]=function(){if(this instanceof HTMLVideoElement)enter(this);"
           "else post({type:'fullscreen-unsupported',value:'element'})};"
           "W.__ogplayFullscreenExit=()=>leave()})();";
}

}  // namespace

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory) {
    return CreateWebContentStorage(std::move(directory), {});
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory, WebContentProxy proxy) {
    Trace("storage factory");
    if (!Available()) return {};
    auto store = std::make_shared<Store>();
    Main([store, directory = std::move(directory), proxy = std::move(proxy)] {
        static std::map<std::string, std::weak_ptr<Environment>> registry;
        const auto key = proxy.username.empty() ? directory : proxy.username;
        auto env = registry[key].lock();
        store->private_profile = directory.empty();
        GUID guid{};
        CoCreateGuid(&guid);
        wchar_t text[40]{};
        StringFromGUID2(guid, text, 40);
        store->profile = directory.empty() ? "private-" + Utf8(text + 1).substr(0, 36) : "Default";
        if (!env) {
            env = std::make_shared<Environment>();
            env->proxy = proxy;
            env->temporary = directory.empty();
            env->directory = directory.empty()
                                 ? std::filesystem::temp_directory_path() / ("OGPlay-WebView-" + store->profile)
                                 : std::filesystem::u8path(directory) / ".ogplay-webview2";
            env->directory = std::filesystem::absolute(env->directory).lexically_normal();
            std::filesystem::create_directories(env->directory);
            registry[key] = env;
            store->environment = env;
            env->Start();
        } else
            store->environment = env;
        store->Start();
    });
    return store;
}

bool WebContentProxySupported() {
    return Available();
}

std::unique_ptr<WebContent> CreateWebContent(bool network, std::shared_ptr<WebContentStorage> storage,
                                             WebContentProxy proxy) {
    Trace("content factory");
    if (!Available()) {
        EngineLog("engine=NoWebEngine: compatible WebView2 Runtime or interactive session unavailable");
        return {};
    }
    if (!storage) storage = CreateWebContentStorage({}, proxy);
    if (!storage) return {};
    auto host = std::make_shared<Host>();
    host->network = network;
    host->store = std::dynamic_pointer_cast<Store>(storage);
    if (!host->store) return {};
    Main([host] { host->Start(); });
    // Creation needs no guest callback. While a guest thread waits here, SDL's
    // main pump/AwaitIdle can complete environment/controller creation safely.
    const auto deadline = Clock::SteadyTimestampNs() + 10'000'000'000ULL;
    while (!host->initialized && Clock::SteadyTimestampNs() < deadline) {
        PumpWebContentEvents();
        SleepPreciseNs(1'000'000);
    }
    if (host->initialized != 1) {
        EngineLog("engine=NoWebEngine: WebView2 environment/controller/capture initialization failed");
        Main([host] { host->Close(); });
        return {};
    }
    EngineLog("engine=WebView2 capture=Windows.Graphics.Capture");
    return std::make_unique<WindowsWebContent>(host);
}

bool CanServiceWebContentEvents() {
    return IsUiThread() && active_web_contents.load(std::memory_order_relaxed) != 0;
}

void DrainWebContentUi() {
    DrainUi();
}

void PumpWebContentEvents() {
    if (!IsUiThread()) return;
    const auto deadline = Clock::SteadyTimestampNs() + 500'000'000ULL;
    for (;;) {
        DrainUi();
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        bool pending{};
        {
            std::lock_guard lock(queue_mutex);
            pending = !ui_queue.empty();
        }
        if (!pending && !retiring_environments) break;
        if (Clock::SteadyTimestampNs() >= deadline) break;
        if (!pending) SleepPreciseNs(1'000'000);
    }
}
}  // namespace ogplay::hal
