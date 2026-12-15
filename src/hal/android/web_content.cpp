#include "ogplay/hal/web_content.h"
#include "ogplay/hal/clock.h"
#include "ogplay/base/encoding.h"
#include "ogplay/base/json.h"
#include "ogplay/base/logger.h"
#include "ogplay/base/text.h"
#include <SDL3/SDL.h>
#include <jni.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>

namespace ogplay::hal {
namespace {
struct Request {
    base::JsonWriter writer;
    base::JsonWriter::Value root{writer.Object()};

    explicit Request(std::string_view operation) { String("op", operation); }

    void String(std::string_view key, std::string_view value) { writer.AddString(root, key, value); }

    void Number(std::string_view key, double value) { writer.AddReal(root, key, value); }

    void Bool(std::string_view key, bool value) { writer.AddBool(root, key, value); }

    std::string Text() { return writer.Serialize(root); }
};

void Log(std::string message) {
    static base::Logger logger;
    static const bool configured = [] {
        logger.AddSink(std::make_shared<base::ConsoleSink>());
        return true;
    }();
    (void)configured;
    logger.Write(base::LogLevel::warn, "hal.webview.android", message);
}

std::string Text(JNIEnv* env, jstring value) {
    if (!value) return {};
    const auto length = env->GetStringLength(value);
    const auto* chars = env->GetStringChars(value, nullptr);
    if (!chars) return {};
    auto text =
        base::Utf16ToUtf8(std::span(reinterpret_cast<const std::uint16_t*>(chars), static_cast<std::size_t>(length)),
                          base::InvalidUtf16Policy::replace);
    env->ReleaseStringChars(value, chars);
    return text.value_or("");
}

struct Env {
    JNIEnv* jni{static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())};

    Env() {
        if (jni) jni->PushLocalFrame(32);
    }

    ~Env() {
        if (jni) jni->PopLocalFrame(nullptr);
    }

    void Check() {
        if (!jni->ExceptionCheck()) return;
        auto error = jni->ExceptionOccurred();
        jni->ExceptionClear();
        auto type = jni->GetObjectClass(error);
        auto method = jni->GetMethodID(type, "toString", "()Ljava/lang/String;");
        auto text = static_cast<jstring>(jni->CallObjectMethod(error, method));
        const auto message = Text(jni, text);
        if (jni->ExceptionCheck()) jni->ExceptionClear();
        throw std::runtime_error("Android WebView: " + message);
    }

    jbyteArray Bytes(std::span<const std::byte> bytes) {
        auto result = jni->NewByteArray(static_cast<jsize>(bytes.size()));
        if (result)
            jni->SetByteArrayRegion(result, 0, static_cast<jsize>(bytes.size()),
                                    reinterpret_cast<const jbyte*>(bytes.data()));
        Check();
        return result;
    }

    jbyteArray Bytes(std::string_view bytes) { return Bytes(std::as_bytes(std::span(bytes.data(), bytes.size()))); }

    jobject Activity() { return static_cast<jobject>(SDL_GetAndroidActivity()); }

    jclass HostClass(jobject activity) {
        auto activity_type = jni->GetObjectClass(activity);
        auto get_loader = jni->GetMethodID(activity_type, "getClassLoader", "()Ljava/lang/ClassLoader;");
        auto loader = jni->CallObjectMethod(activity, get_loader);
        auto loader_type = jni->GetObjectClass(loader);
        auto load = jni->GetMethodID(loader_type, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
        auto name = jni->NewStringUTF("org.poping520.ogplay.game.HostWebContent");
        auto result = static_cast<jclass>(jni->CallObjectMethod(loader, load, name));
        Check();
        return result;
    }
};

struct Shared {
    std::mutex mutex;
    bool closed{};
    std::deque<WebContentEvent> events;
    std::optional<WebContentFrame> frame;
    WebContentFrame spare;
    std::string session;
    std::function<void()> wake;
    std::map<std::string, std::function<void(std::string)>> completions;

    void Event(WebContentEvent event) {
        std::function<void(std::string)> complete;
        {
            std::lock_guard lock(mutex);
            if (closed) return;
            if (event.type == "session") {
                session = std::move(event.value);
                return;
            }
            if (event.type == "complete") {
                auto it = completions.find(event.id);
                if (it == completions.end()) return;
                complete = std::move(it->second);
                completions.erase(it);
            } else {
                const bool notify = events.empty();
                events.push_back(std::move(event));
                if (notify && wake) wake();
                return;
            }
        }
        complete(std::move(event.value));
    }
};

std::mutex registry_mutex;
std::map<std::uint64_t, std::weak_ptr<Shared>> registry;
std::atomic<std::uint64_t> sequence{};

std::shared_ptr<Shared> Find(jlong token) {
    std::lock_guard lock(registry_mutex);
    auto it = registry.find(static_cast<std::uint64_t>(token));
    return it == registry.end() ? nullptr : it->second.lock();
}

void ProxyFields(Request& request, const WebContentProxy& proxy) {
    request.String("host", proxy.host);
    request.Number("port", proxy.port);
    request.String("username", proxy.username);
    request.String("password", proxy.password);
    request.String("realm", proxy.realm);
    request.String("certificate", base::EncodeBase64(proxy.certificate));
}

class Peer {
public:
    std::shared_ptr<Shared> state{std::make_shared<Shared>()};
    const std::uint64_t token{++sequence};
    jobject object{};

    Peer() {
        std::lock_guard lock(registry_mutex);
        registry[token] = state;
    }

    virtual ~Peer() {
        try {
            Request close("close");
            Send(close);
        } catch (const std::exception& e) {
            Log(e.what());
        }
        std::map<std::string, std::function<void(std::string)>> pending;
        {
            std::lock_guard lock(state->mutex);
            state->closed = true;
            state->wake = {};
            state->events.clear();
            state->frame.reset();
            pending = std::move(state->completions);
        }
        for (auto& [_, fn] : pending)
            fn("unavailable");
        {
            std::lock_guard lock(registry_mutex);
            registry.erase(token);
        }
        Env env;
        if (env.jni && object) env.jni->DeleteGlobalRef(object);
    }

    void Send(Request& request, const std::optional<std::vector<std::byte>>& data = {}) {
        if (!object) return;
        Env env;
        if (!env.jni) return;
        auto type = env.jni->GetObjectClass(object);
        auto method = env.jni->GetMethodID(type, "command", "([B[B)V");
        auto json = env.Bytes(request.Text());
        auto bytes = data ? env.Bytes(*data) : nullptr;
        env.jni->CallVoidMethod(object, method, json, bytes);
        env.Check();
    }
};

class Storage final : public WebContentStorage, public Peer {
public:
    void Command(std::string operation, std::string url, std::string value,
                 std::function<void(std::string)> complete) override {
        const auto id = std::to_string(++sequence);
        {
            std::lock_guard lock(state->mutex);
            state->completions[id] = std::move(complete);
        }
        Request request("storage");
        request.String("id", id);
        request.String("operation", operation);
        request.String("url", url);
        request.String("value", value);
        try {
            Send(request);
        } catch (...) {
            state->Event({"complete", id, "unavailable", {}});
            throw;
        }
    }
};

class Content final : public WebContent, public Peer {
    std::shared_ptr<Storage> storage_;

public:
    explicit Content(std::shared_ptr<Storage> storage) : storage_(std::move(storage)) {}

    void Load(std::string url, std::string headers, std::optional<std::vector<std::byte>> post) override {
        Request r("load");
        r.String("url", url);
        r.String("headers", headers);
        r.Bool("post", post.has_value());
        Send(r, post);
    }

    void LoadData(std::string base, std::vector<std::byte> data, std::string mime, std::string encoding) override {
        Request r("data");
        r.String("url", base);
        r.String("mime", mime);
        r.String("encoding", encoding);
        Send(r, std::move(data));
    }

    void Script(std::string source, std::string id) override {
        Request r("script");
        r.String("source", source);
        r.String("id", id);
        Send(r);
    }

    void Configure(int width, int height, float density, bool visible, bool javascript, std::string agent,
                   std::string script) override {
        Request r("configure");
        r.Number("width", width);
        r.Number("height", height);
        r.Number("density", density);
        r.Bool("visible", visible);
        r.Bool("javascript", javascript);
        r.String("agent", agent);
        r.String("script", script);
        Send(r);
    }

    void AdoptWindow(WebContent& opener, std::string id) override {
        if (auto* source = dynamic_cast<Content*>(&opener)) {
            Request r("adopt");
            r.String("opener", std::to_string(source->token));
            r.String("id", id);
            Send(r);
        }
    }

    void Pause(bool paused) override {
        Request r("pause");
        r.Bool("paused", paused);
        Send(r);
    }

    void DataCommand(std::string command, std::string id) override {
        Request r("command");
        r.String("command", command);
        r.String("id", id);
        Send(r);
    }

    void Background(std::uint32_t argb) override {
        Request r("background");
        r.Number("color", argb);
        Send(r);
    }

    void Stop() override {
        Request r("stop");
        Send(r);
    }

    std::string SessionState() override {
        std::lock_guard lock(state->mutex);
        return state->session;
    }

    void RestoreSession(std::string session) override {
        Request r("restore");
        r.String("state", session);
        Send(r);
    }

    void Navigate(int steps) override {
        Request r("navigate");
        r.Number("steps", steps);
        Send(r);
    }

    void SetEventWake(std::function<void()> wake) override {
        std::lock_guard lock(state->mutex);
        state->wake = std::move(wake);
        if (!state->events.empty() && state->wake) state->wake();
    }

    void Reply(std::string id, std::optional<std::string> value) override {
        Request r("reply");
        r.String("id", id);
        r.Bool("present", value.has_value());
        r.String("value", value.value_or(""));
        Send(r);
    }

    bool SupportsTouch() const override { return true; }

    void Touch(const WebTouchEvent& event) override {
        Request r("touch");
        switch (event.phase) {
        case WebTouchPhase::down: r.String("phase", "down"); break;
        case WebTouchPhase::move: r.String("phase", "move"); break;
        case WebTouchPhase::up: r.String("phase", "up"); break;
        case WebTouchPhase::cancel: r.String("phase", "cancel"); break;
        }
        r.writer.AddUnsignedInteger(r.root, "index", event.changed_index);
        r.writer.AddInteger(r.root, "elapsed", event.elapsed_ms);
        const auto points = r.writer.Array();
        for (const auto& point : event.points) {
            const auto item = r.writer.Object();
            r.writer.AddInteger(item, "id", point.id);
            r.writer.AddReal(item, "x", point.x);
            r.writer.AddReal(item, "y", point.y);
            r.writer.AddReal(item, "pressure", point.pressure);
            r.writer.Append(points, item);
        }
        r.writer.Add(r.root, "points", points);
        Send(r);
    }

    void Pointer(int action, float x, float y) override {
        Request r("pointer");
        r.Number("action", action);
        r.Number("x", x);
        r.Number("y", y);
        Send(r);
    }

    void Focus(bool focused) override {
        Request r("focus");
        r.Bool("focused", focused);
        Send(r);
    }

    void NavigationDecision(std::string id, bool allow) override {
        Request r("decision");
        r.String("id", id);
        r.Bool("allow", allow);
        Send(r);
    }

    void Resource(std::string id, std::string mime, std::string encoding,
                  std::optional<std::vector<std::byte>> data) override {
        Request r("resource");
        r.String("id", id);
        r.String("mime", mime);
        r.String("encoding", encoding);
        r.Bool("present", data.has_value());
        Send(r, data);
    }

    std::optional<WebContentEvent> Poll() override {
        std::lock_guard lock(state->mutex);
        if (state->events.empty()) return {};
        auto event = std::move(state->events.front());
        state->events.pop_front();
        return event;
    }

    std::optional<WebContentFrame> TakeFrame() override {
        std::lock_guard lock(state->mutex);
        auto frame = std::move(state->frame);
        state->frame.reset();
        return frame;
    }

    void RecycleFrame(WebContentFrame frame) override {
        std::lock_guard lock(state->mutex);
        state->spare = std::move(frame);
    }
};
}  // namespace

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory) {
    return CreateWebContentStorage(std::move(directory), {});
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory, WebContentProxy proxy) {
    // WebView 124 cannot delete a profile loaded by this process, even after
    // destroying every View. Do not create on-disk profiles for private/ephemeral use.
    if (directory.empty()) {
        Log("Temporary profile cannot be retired by this WebView API; using offline engine");
        return {};
    }
    try {
        Env env;
        if (!env.jni) return {};
        auto activity = env.Activity();
        if (!activity) return {};
        auto type = env.HostClass(activity);
        auto method = env.jni->GetStaticMethodID(type, "createStore", "(Landroid/app/Activity;J[B)Ljava/lang/Object;");
        Request request("create");
        request.String("directory", directory);
        ProxyFields(request, proxy);
        auto result = std::make_shared<Storage>();
        auto object = env.jni->CallStaticObjectMethod(type, method, activity, static_cast<jlong>(result->token),
                                                      env.Bytes(request.Text()));
        env.Check();
        if (!object) return {};
        result->object = env.jni->NewGlobalRef(object);
        return result;
    } catch (const std::exception& e) {
        Log(e.what());
        return {};
    }
}

bool WebContentProxySupported() {
    Env env;
    return env.jni && env.Activity();
}

std::unique_ptr<WebContent> CreateWebContent(bool online, std::shared_ptr<WebContentStorage> storage,
                                             WebContentProxy proxy) {
    auto store = std::dynamic_pointer_cast<Storage>(storage);
    if (!store) return {};
    try {
        Env env;
        if (!env.jni) return {};
        auto activity = env.Activity();
        if (!activity) return {};
        auto type = env.HostClass(activity);
        auto method = env.jni->GetStaticMethodID(type, "createContent",
                                                 "(Landroid/app/Activity;JLjava/lang/Object;[B)Ljava/lang/Object;");
        auto result = std::make_unique<Content>(store);
        Request request("create");
        request.Bool("online", online);
        ProxyFields(request, proxy);
        auto object = env.jni->CallStaticObjectMethod(type, method, activity, static_cast<jlong>(result->token),
                                                      store->object, env.Bytes(request.Text()));
        env.Check();
        if (!object) return {};
        result->object = env.jni->NewGlobalRef(object);
        return result;
    } catch (const std::exception& e) {
        Log(e.what());
        return {};
    }
}

void PumpWebContentEvents() {}  // Android's main Looper owns dispatch; SDL never pumps it.
}  // namespace ogplay::hal

extern "C" {
JNIEXPORT jlong JNICALL Java_org_poping520_ogplay_game_HostWebContent_nativeNow(JNIEnv*, jclass) {
    return static_cast<jlong>(ogplay::hal::Clock::SteadyTimestampNs() / 1000000);
}

JNIEXPORT void JNICALL Java_org_poping520_ogplay_game_HostWebContent_nativeEvent(JNIEnv* env, jclass, jlong token,
                                                                                 jobjectArray fields) {
    try {
        auto state = ogplay::hal::Find(token);
        if (!state || !fields || env->GetArrayLength(fields) != 4) return;
        std::array<std::string, 4> strings;
        for (jsize i = 0; i < 4; ++i) {
            auto value = static_cast<jstring>(env->GetObjectArrayElement(fields, i));
            strings[static_cast<std::size_t>(i)] = ogplay::hal::Text(env, value);
            env->DeleteLocalRef(value);
        }
        state->Event({std::move(strings[0]), std::move(strings[1]), std::move(strings[2]), std::move(strings[3])});
    } catch (const std::exception& error) {
        ogplay::hal::Log(error.what());
    }
}

JNIEXPORT void JNICALL Java_org_poping520_ogplay_game_HostWebContent_nativeFrame(JNIEnv* env, jclass, jlong token,
                                                                                 jint width, jint height,
                                                                                 jobject buffer, jint offset,
                                                                                 jint row_stride, jint pixel_stride) {
    try {
        auto state = ogplay::hal::Find(token);
        if (!state) return;
        const auto* bytes = static_cast<const std::uint8_t*>(env->GetDirectBufferAddress(buffer));
        const auto capacity = env->GetDirectBufferCapacity(buffer);
        if (!bytes || width < 1 || height < 1 || width > 8192 || height > 8192 ||
            static_cast<std::int64_t>(width) * height > 16 * 1024 * 1024 || pixel_stride < 4 || offset < 0 ||
            row_stride < static_cast<std::int64_t>(width) * pixel_stride ||
            offset + static_cast<std::int64_t>(height - 1) * row_stride +
                    static_cast<std::int64_t>(width - 1) * pixel_stride + 4 >
                capacity)
            throw std::invalid_argument("Invalid Android WebView frame");
        std::lock_guard lock(state->mutex);
        if (state->closed) return;
        auto frame = std::move(state->spare);
        frame.width = width;
        frame.height = height;
        frame.argb.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const auto* p = bytes + offset + static_cast<std::size_t>(y) * static_cast<std::size_t>(row_stride) +
                                static_cast<std::size_t>(x) * static_cast<std::size_t>(pixel_stride);
                const std::uint32_t a = p[3];
                const auto straight = [a](std::uint32_t color) {
                    return a ? std::min(255U, (color * 255U + a / 2U) / a) : 0U;
                };
                frame
                    .argb[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] =
                    (a << 24U) | (straight(p[0]) << 16U) | (straight(p[1]) << 8U) | straight(p[2]);
            }
        if (state->frame) state->spare = std::move(*state->frame);
        state->frame = std::move(frame);
        const bool notify = state->events.empty();
        if (std::none_of(state->events.begin(), state->events.end(), [](const auto& e) { return e.type == "frame"; }))
            state->events.push_back({"frame", {}, {}, {}});
        if (notify && state->wake) state->wake();
    } catch (const std::exception& error) {
        ogplay::hal::Log(error.what());
    }
}
}
