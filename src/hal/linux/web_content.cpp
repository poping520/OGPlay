#include "ogplay/base/json.h"
#include "ogplay/hal/web_content.h"
#include "ogplay/hal/clock.h"

#include <SDL3/SDL.h>
#include <webkit2/webkit2.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <sstream>
#include <utility>

namespace ogplay::hal {
namespace {
using Action = std::function<void()>;
using Completion = std::function<void(bool)>;
std::atomic<int> active{};

bool Main() {
    return gettid() == getpid();
}

void Later(Action action, unsigned delay = 0) {
    auto run = +[](void* p) -> gboolean {
        (*static_cast<Action*>(p))();
        return G_SOURCE_REMOVE;
    };
    auto destroy = +[](void* p) { delete static_cast<Action*>(p); };
    if (delay)
        g_timeout_add_full(G_PRIORITY_DEFAULT, delay, run, new Action(std::move(action)), destroy);
    else
        g_idle_add_full(G_PRIORITY_DEFAULT, run, new Action(std::move(action)), destroy);
}

template <class T>
std::shared_ptr<T> OnUi(T* value) {
    ++active;
    return {value, [](T* p) {
                auto release = [p] {
                    delete p;
                    --active;
                };
                if (Main())
                    release();
                else
                    Later(release);
            }};
}

std::string Text(const char* p) {
    return p ? p : "";
}

std::string Take(char* p) {
    auto s = Text(p);
    g_free(p);
    return s;
}

std::string Json(const std::string& s) {
    base::JsonWriter writer;
    return writer.Serialize(writer.String(s));
}
struct Store;
std::vector<std::weak_ptr<Store>> stores;

struct Store : WebContentStorage, std::enable_shared_from_this<Store> {
    WebContentProxy proxy;
    std::string path;
    WebKitWebContext* context{};
    WebKitWebView* warm{};
    GTlsCertificate* leaf{};
    GSocket* closedPort{};
    bool ready{}, failed{}, loading{}, loadError{};
    unsigned attempt{}, generation{};
    std::uint64_t before{};
    std::vector<Completion> waiting;

    Store(std::string dir, WebContentProxy config) : proxy(std::move(config)), path(std::move(dir)) {}

    ~Store() override {
        if (warm) g_signal_handlers_disconnect_by_data(warm, this);
        g_clear_object(&warm);
        g_clear_object(&context);
        g_clear_object(&leaf);
        g_clear_object(&closedPort);
        for (auto& cb : waiting)
            cb(false);
    }

    static gboolean Authenticate(WebKitWebView*, WebKitAuthenticationRequest* request, gpointer data) {
        const auto& config = static_cast<Store*>(data)->proxy;
        if (!webkit_authentication_request_is_for_proxy(request)) return FALSE;
        if (!config.port ||
            webkit_authentication_request_get_scheme(request) != WEBKIT_AUTHENTICATION_SCHEME_HTTP_BASIC ||
            webkit_authentication_request_is_retry(request) ||
            Text(webkit_authentication_request_get_host(request)) != config.host ||
            webkit_authentication_request_get_port(request) != config.port ||
            Text(webkit_authentication_request_get_realm(request)) != config.realm) {
            webkit_authentication_request_cancel(request);
            return TRUE;
        }
        auto credential =
            webkit_credential_new(config.username.c_str(), config.password.c_str(), WEBKIT_CREDENTIAL_PERSISTENCE_NONE);
        webkit_authentication_request_authenticate(request, credential);
        webkit_credential_free(credential);
        return TRUE;
    }

    WebKitWebView* NewView(WebKitWebView* related = nullptr) {
        auto web = WEBKIT_WEB_VIEW(related ? webkit_web_view_new_with_related_view(related)
                                           : webkit_web_view_new_with_context(context));
        auto settings = webkit_web_view_get_settings(web);
        webkit_settings_set_hardware_acceleration_policy(settings, WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER);
        webkit_settings_set_enable_webrtc(settings, false);
        webkit_settings_set_allow_file_access_from_file_urls(settings, false);
        webkit_settings_set_allow_universal_access_from_file_urls(settings, false);
        if (!related) g_signal_connect(web, "authenticate", G_CALLBACK(Authenticate), this);
        return web;
    }

    void Complete(bool ok) {
        ready = ok;
        failed = !ok;
        loading = false;
        ++generation;
        auto callbacks = std::exchange(waiting, {});
        for (auto& cb : callbacks)
            cb(ok);
    }

    void Finished(bool ok) {
        if (!loading) return;
        loading = false;
        ++generation;
        if (ok || attempt == 12) {
            Complete(ok);
            return;
        }
        auto delay = attempt % 6 ? 50U << ((attempt % 6) - 1) : 0;
        Later(
            [weak = weak_from_this()] {
                if (auto self = weak.lock()) self->Try();
            },
            delay);
    }

    void Try() {
        if (attempt % 6 == 0) {
            if (warm) g_signal_handlers_disconnect_by_data(warm, this);
            g_clear_object(&warm);
            warm = NewView();
            g_object_ref_sink(warm);
            g_signal_connect(
                warm, "load-failed",
                G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent, const char*, GError*, Store* self) -> gboolean {
                    self->loadError = true;
                    return TRUE;
                }),
                this);
            g_signal_connect(warm, "load-changed",
                             G_CALLBACK(+[](WebKitWebView* web, WebKitLoadEvent event, Store* self) {
                                 if (event != WEBKIT_LOAD_FINISHED || !self->loading) return;
                                 auto resource = webkit_web_view_get_main_resource(web);
                                 auto response = resource ? webkit_web_resource_get_response(resource) : nullptr;
                                 self->Finished(!self->loadError && response &&
                                                webkit_uri_response_get_status_code(response) == 200 &&
                                                self->proxy.authenticatedLoads() > self->before);
                             }),
                             this);
        }
        before = proxy.authenticatedLoads();
        ++attempt;
        loading = true;
        loadError = false;
        Later(
            [weak = weak_from_this(), token = ++generation] {
                if (auto s = weak.lock(); s && s->generation == token) {
                    s->loadError = true;
                    webkit_web_view_stop_loading(s->warm);
                    s->Finished(false);
                }
            },
            2000);
        webkit_web_view_load_uri(warm, "http://ogplay-webview.invalid/");
    }

    void AuthenticateAgain(Completion done) {
        waiting.push_back(std::move(done));
        if (waiting.size() > 1) return;
        ready = false;
        failed = false;
        attempt = 0;
        Try();
    }

    bool InitContext();

    bool Init() {
        // GTK/WebKit may clear the EGL binding while probing graphics support.
        // Detach through SDL so its thread-local cache cannot skip the restore.
        auto current = SDL_GL_GetCurrentContext();
        if (!current) return InitContext();
        auto window = SDL_GL_GetCurrentWindow();
        if (!SDL_GL_MakeCurrent(nullptr, nullptr)) return false;
        bool ok = InitContext();
        return SDL_GL_MakeCurrent(window, current) && ok;
    }

    void Ensure(Completion cb) {
        if (ready || failed) {
            cb(ready);
            return;
        }
        if (!waiting.empty()) {
            waiting.push_back(std::move(cb));
            return;
        }
        if (!Init()) {
            failed = true;
            cb(false);
            return;
        }
        if (proxy.port)
            AuthenticateAgain(std::move(cb));
        else {
            ready = true;
            cb(true);
        }
    }

    void Command(std::string op, std::string url, std::string value,
                 std::function<void(std::string)> complete) override;
};

struct Barrier {
    size_t left{};
    bool success = true;
    Completion done;

    void Arrive(bool ok) {
        success &= ok;
        if (!--left) done(success);
    }
};

void EachStore(const std::string& realm, std::function<void(Store&, Completion)> apply, Completion done) {
    std::vector<std::shared_ptr<Store>> all;
    std::erase_if(stores, [](auto& weak) { return weak.expired(); });
    for (auto& weak : stores)
        if (auto s = weak.lock(); s && s->proxy.realm == realm) all.push_back(s);
    if (all.empty()) {
        done(false);
        return;
    }
    auto barrier = std::make_shared<Barrier>(Barrier{all.size(), true, std::move(done)});
    for (auto& s : all)
        apply(*s, [barrier](bool ok) { barrier->Arrive(ok); });
}

void Scheme(WebKitURISchemeRequest*, gpointer);

bool Store::InitContext() {
    if (!gtk_init_check(nullptr, nullptr)) return false;
    std::string address;
    if (proxy.port) {
        if (!proxy.install || !proxy.authenticatedLoads || proxy.realm.empty() || proxy.certificate.empty())
            return false;
        auto bytes = g_byte_array_new();
        g_byte_array_append(bytes, reinterpret_cast<const guint8*>(proxy.certificate.data()),
                            static_cast<guint>(proxy.certificate.size()));
        leaf = G_TLS_CERTIFICATE(g_initable_new(g_tls_backend_get_certificate_type(g_tls_backend_get_default()),
                                                nullptr, nullptr, "certificate", bytes, nullptr));
        g_byte_array_unref(bytes);
        if (!leaf) return false;
        address = "http://" + proxy.host + ":" + std::to_string(proxy.port);
    } else {
        // Standalone offline users have no runtime proxy. Reserve an unlistened
        // loopback port for the entire context lifetime, so no other service can own it.
        closedPort = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, nullptr);
        if (!closedPort) return false;
        auto local = g_inet_socket_address_new_from_string("127.0.0.1", 0);
        bool bound = g_socket_bind(closedPort, local, false, nullptr);
        g_object_unref(local);
        if (!bound) return false;
        auto addr = g_socket_get_local_address(closedPort, nullptr);
        if (!addr) return false;
        address = "http://127.0.0.1:" + std::to_string(g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(addr)));
        g_object_unref(addr);
    }
    auto root = std::filesystem::path(path) / "WebKitGTK";
    if (!path.empty()) {
        std::error_code error;
        std::filesystem::create_directories(root, error);
        if (error || !std::filesystem::is_directory(std::filesystem::symlink_status(root, error))) return false;
    }
    auto manager = path.empty()
                       ? webkit_website_data_manager_new_ephemeral()
                       : webkit_website_data_manager_new("base-data-directory", (root / "data").c_str(),
                                                         "base-cache-directory", (root / "cache").c_str(), nullptr);
    auto settings = webkit_network_proxy_settings_new(address.c_str(), nullptr);
    for (auto scheme : {"http", "https", "ws", "wss"})
        webkit_network_proxy_settings_add_proxy_for_scheme(settings, scheme, address.c_str());
    webkit_website_data_manager_set_network_proxy_settings(manager, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, settings);
    webkit_network_proxy_settings_free(settings);
    context = webkit_web_context_new_with_website_data_manager(manager);
    g_object_unref(manager);
    auto cookies = webkit_web_context_get_cookie_manager(context);
    if (!path.empty())
        webkit_cookie_manager_set_persistent_storage(cookies, (root / "cookies.sqlite").c_str(),
                                                     WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    for (auto scheme : {"ogfile", "ogcontent"}) {
        webkit_web_context_register_uri_scheme(context, scheme, Scheme, nullptr, nullptr);
        auto security = webkit_web_context_get_security_manager(context);
        webkit_security_manager_register_uri_scheme_as_cors_enabled(security, scheme);
    }
    if (!proxy.port) return true;
    stores.emplace_back(weak_from_this());
    auto realm = proxy.realm;
    proxy.install({[realm](std::string host, Completion done) {
                       Later([realm, host = std::move(host), done = std::move(done)] {
                           EachStore(
                               realm,
                               [&](Store& s, Completion cb) {
                                   webkit_web_context_allow_tls_certificate_for_host(s.context, s.leaf, host.c_str());
                                   // A round trip over the same NetworkProcess connection orders the pin before CONNECT.
                                   webkit_cookie_manager_get_accept_policy(
                                       webkit_web_context_get_cookie_manager(s.context), nullptr,
                                       +[](GObject* o, GAsyncResult* r, gpointer p) {
                                           std::unique_ptr<Completion> callback(static_cast<Completion*>(p));
                                           GError* error = nullptr;
                                           webkit_cookie_manager_get_accept_policy_finish(WEBKIT_COOKIE_MANAGER(o), r,
                                                                                          &error);
                                           (*callback)(!error);
                                           g_clear_error(&error);
                                       },
                                       new Completion([store = s.shared_from_this(), cb = std::move(cb)](bool ok) {
                                           Later([store, cb, ok] { cb(ok); });
                                       }));
                               },
                               done);
                       });
                   },
                   [realm](Action done) {
                       Later([realm, done = std::move(done)] {
                           EachStore(
                               realm, [](Store& s, Completion cb) { s.AuthenticateAgain(std::move(cb)); },
                               [done](bool) { done(); });
                       });
                   }});
    return true;
}

using Result = std::function<void(std::string)>;
using Async = std::function<void(GObject*, GAsyncResult*)>;

void Finish(GObject* o, GAsyncResult* r, gpointer p) {
    std::unique_ptr<Async> cb(static_cast<Async*>(p));
    (*cb)(o, r);
}

void Store::Command(std::string op, std::string url, std::string value, Result complete) {
    Later([weak = weak_from_this(), op, url, value, reply = std::move(complete)] {
        auto self = weak.lock();
        if (!self) {
            reply("");
            return;
        }
        self->Ensure([weak, op, url, value, reply](bool ok) {
            auto self = weak.lock();
            if (!self) {
                reply("");
                return;
            }
            // WebKit releases the GTask and its CookieManager after the finish
            // callback. Keep their owning context through that dispatch.
            auto complete = [self, reply](std::string result) {
                Later([self, reply, result = std::move(result)] { reply(result); });
            };
            if (!ok) {
                complete("");
                return;
            }
            auto cookies = webkit_web_context_get_cookie_manager(self->context);
            if (op == "accept")
                webkit_cookie_manager_set_accept_policy(cookies, value == "true" ? WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS
                                                                                 : WEBKIT_COOKIE_POLICY_ACCEPT_NEVER);
            if (op == "clearStorage" || op == "removeAll") {
                auto flags = op == "removeAll"
                                 ? WEBKIT_WEBSITE_DATA_COOKIES
                                 : static_cast<WebKitWebsiteDataTypes>(WEBKIT_WEBSITE_DATA_LOCAL_STORAGE |
                                                                       WEBKIT_WEBSITE_DATA_INDEXEDDB_DATABASES);
                webkit_website_data_manager_clear(webkit_web_context_get_website_data_manager(self->context), flags, 0,
                                                  nullptr, Finish, new Async([complete](auto o, auto r) {
                                                      webkit_website_data_manager_clear_finish(
                                                          WEBKIT_WEBSITE_DATA_MANAGER(o), r, nullptr);
                                                      complete("");
                                                  }));
                return;
            }
            if (op == "set") {
                auto uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
                auto cookie = uri ? soup_cookie_parse(value.c_str(), uri) : nullptr;
                if (uri) g_uri_unref(uri);
                if (!cookie) {
                    complete("");
                    return;
                }
                webkit_cookie_manager_add_cookie(
                    cookies, cookie, nullptr, Finish, new Async([complete](auto o, auto r) {
                        webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(o), r, nullptr);
                        complete("");
                    }));
                soup_cookie_free(cookie);
                return;
            }
            if (op == "get" || op == "has" || op == "removeSession") {
                auto cb = new Async([op, complete](auto o, auto r) {
                    auto manager = WEBKIT_COOKIE_MANAGER(o);
                    auto list = op == "get" ? webkit_cookie_manager_get_cookies_finish(manager, r, nullptr)
                                            : webkit_cookie_manager_get_all_cookies_finish(manager, r, nullptr);
                    std::string result;
                    auto remaining = std::make_shared<size_t>(1);
                    for (auto item = list; item; item = item->next) {
                        auto c = static_cast<SoupCookie*>(item->data);
                        if (op == "removeSession" && !soup_cookie_get_expires(c)) {
                            ++*remaining;
                            webkit_cookie_manager_delete_cookie(
                                manager, c, nullptr, Finish,
                                new Async([remaining, complete](auto object, auto response) {
                                    webkit_cookie_manager_delete_cookie_finish(WEBKIT_COOKIE_MANAGER(object), response,
                                                                               nullptr);
                                    if (!--*remaining) complete("");
                                }));
                        } else if (op == "get") {
                            if (!result.empty()) result += "; ";
                            result += Take(soup_cookie_to_cookie_header(c));
                        }
                        soup_cookie_free(c);
                    }
                    if (op == "has") result = list ? "true" : "false";
                    g_list_free(list);
                    if (!--*remaining) complete(result);
                });
                if (op == "get")
                    webkit_cookie_manager_get_cookies(cookies, url.c_str(), nullptr, Finish, cb);
                else
                    webkit_cookie_manager_get_all_cookies(cookies, nullptr, Finish, cb);
                return;
            }
            complete(op == "available" ? "true" : "");
        });
    });
}

struct Page : std::enable_shared_from_this<Page> {
    std::shared_ptr<Store> store;
    GtkWidget* window{};
    WebKitWebView* web{};
    std::mutex mutex;
    Action wake;
    std::deque<WebContentEvent> events;
    std::optional<WebContentFrame> frame;
    std::vector<std::uint32_t> recycled;
    std::string session;
    std::map<std::string, WebKitURISchemeRequest*> requests;
    std::map<std::string, WebKitScriptDialog*> dialogs;
    std::map<std::string, WebKitPolicyDecision*> decisions;
    std::deque<Action> commands;
    // WebKitGTK does not add substitute data loads to the back-forward list.
    // Preserve the original bytes so navigating to one cannot fetch its base URL.
    std::vector<Action> history;
    size_t current{};

    void Visit(Action action) {
        if (!history.empty()) history.resize(current + 1);
        current = history.size();
        history.push_back(std::move(action));
        AfterAuthentication(history.back());
    }

    bool busy{}, online{}, visible{}, paused{}, failed{}, dirty{};
    int width = 1, height = 1;
    unsigned sequence{};

    std::string Key() { return std::to_string(++sequence); }

    void Event(std::string type, std::string id = {}, std::string value = {}, std::string detail = {}) {
        Action notify;
        {
            std::lock_guard lock(mutex);
            events.push_back({std::move(type), std::move(id), std::move(value), std::move(detail)});
            notify = wake;
        }
        if (notify) notify();
    }

    void Drain() {
        while (!busy && !commands.empty()) {
            auto action = std::move(commands.front());
            commands.pop_front();
            action();
        }
    }

    ~Page();
    void Init(WebKitWebView* child = nullptr);
    void Bind();
    void AfterAuthentication(Action action);
    void Unbind();
    void Message(const std::string& body);
    bool multiple{}, pinch{};
    double density = 1, zoom = 1;
    std::map<std::string, WebKitWebView*> children;
    std::map<std::string, WebKitAuthenticationRequest*> challenges;
    std::map<int, std::pair<float, float>> positions;
    void Capture();

    void Error(std::string url, std::string message) {
        failed = true;
        Event("error", !online ? "-2" : url.starts_with("https:") ? "-11" : "-1", url, message);
        Event("finished", {}, url);
    }
};

void Missing(WebKitURISchemeRequest* request) {
    auto error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Local WebView resource unavailable");
    webkit_uri_scheme_request_finish_error(request, error);
    g_error_free(error);
}

void Scheme(WebKitURISchemeRequest* request, gpointer) {
    auto web = webkit_uri_scheme_request_get_web_view(request);
    auto page = web ? static_cast<Page*>(g_object_get_data(G_OBJECT(web), "og-page")) : nullptr;
    if (!page) {
        Missing(request);
        return;
    }
    auto key = page->Key();
    page->requests.emplace(key, WEBKIT_URI_SCHEME_REQUEST(g_object_ref(request)));
    page->Event("resource", key, Text(webkit_uri_scheme_request_get_uri(request)));
}

Page::~Page() {
    Unbind();
}

void Page::Unbind() {
    if (!web) return;
    auto manager = webkit_web_view_get_user_content_manager(web);
    g_object_set_data(G_OBJECT(web), "og-page", nullptr);
    g_signal_handlers_disconnect_by_data(web, store.get());
    g_signal_handlers_disconnect_by_data(manager, this);
    g_signal_handlers_disconnect_by_data(web, this);
    g_signal_handlers_disconnect_by_data(window, this);
    for (auto& [_, req] : requests) {
        Missing(req);
        g_object_unref(req);
    }
    for (auto& [_, dialog] : dialogs) {
        webkit_script_dialog_close(dialog);
        webkit_script_dialog_unref(dialog);
    }
    for (auto& [_, decision] : decisions) {
        webkit_policy_decision_ignore(decision);
        g_object_unref(decision);
    }
    for (auto& [_, request] : challenges) {
        webkit_authentication_request_cancel(request);
        g_object_unref(request);
    }
    for (auto& [_, child] : children) {
        gtk_widget_destroy(GTK_WIDGET(child));
        g_object_unref(child);
    }
    challenges.clear();
    requests.clear();
    decisions.clear();
    dialogs.clear();
    children.clear();
    gtk_widget_destroy(window);
    web = nullptr;
}

void Page::Capture() {
    if (!visible || paused || !dirty) return;
    auto surface = gtk_offscreen_window_get_surface(GTK_OFFSCREEN_WINDOW(window));
    if (!surface || gtk_widget_get_allocated_width(window) != width ||
        gtk_widget_get_allocated_height(window) != height) {
        dirty = false;
        return;
    }
    auto image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(image) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(image);
        return;
    }
    auto cr = cairo_create(image);
    cairo_set_source_surface(cr, surface, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(image);
    auto pixels = reinterpret_cast<const std::uint32_t*>(cairo_image_surface_get_data(image));
    WebContentFrame next{width, height, {}};
    {
        std::lock_guard lock(mutex);
        next.argb.swap(recycled);
    }
    next.argb.assign(pixels, pixels + static_cast<size_t>(width) * static_cast<size_t>(height));
    cairo_surface_destroy(image);
    for (auto& px : next.argb) {
        auto alpha = px >> 24;
        if (alpha && alpha != 255) {
            auto channel = [&](unsigned shift) { return (((px >> shift) & 255) * 255 + alpha / 2) / alpha; };
            px = alpha << 24 | channel(16) << 16 | channel(8) << 8 | channel(0);
        }
    }
    dirty = false;
    bool notify;
    {
        std::lock_guard lock(mutex);
        notify = !frame;
        frame = std::move(next);
    }
    if (notify) Event("frame");
}

void Page::AfterAuthentication(Action action) {
    if (store->ready) {
        action();
        return;
    }
    busy = true;
    store->Ensure([weak = weak_from_this(), action = std::move(action)](bool ok) {
        if (auto page = weak.lock()) {
            if (ok)
                action();
            else
                page->Event("unavailable");
            page->busy = false;
            page->Drain();
        }
    });
}

void Page::Message(const std::string& body) {
    base::JsonParseError error;
    if (auto data = base::JsonDocument::ParseStrict(body, error)) {
        auto field = [&](const char* name) { return data->Root().Member(name).value_or(base::JsonValue{}); };
        auto type = field("type").String().value_or("");
        if (type == "layout" || type == "zoom" || (type == "pinch" && pinch)) {
            if (type == "layout") {
                zoom = 1;
                if (field("wide").Bool().value_or(false)) {
                    auto meta = field("meta").String().value_or("");
                    if (field("overview").Bool().value_or(false) && meta.find("device-width") == meta.npos)
                        zoom = width / density / 980;
                    auto scale = meta.find("initial-scale=");
                    if (scale != meta.npos) {
                        double number = g_ascii_strtod(std::string(meta.substr(scale + 14)).c_str(), nullptr);
                        if (number > 0) zoom = number;
                    }
                }
                auto initial = field("initial").Number().value_or(0);
                if (initial > 0) zoom = initial / 100;
            } else
                zoom = type == "zoom" ? field("scale").Number().value_or(zoom)
                                      : zoom * field("ratio").Number().value_or(1);
            zoom = std::clamp(zoom, .05, 5.);
            webkit_web_view_set_zoom_level(web, density * zoom);
            Event("interaction", {}, "{\"type\":\"scale\",\"value\":" + std::to_string(zoom) + "}");
        }
    }
    Event("interaction", {}, body);
}

void Page::Init(WebKitWebView* child) {
    window = gtk_offscreen_window_new();
    auto visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(window));
    if (visual) gtk_widget_set_visual(window, visual);
    gtk_widget_set_app_paintable(window, TRUE);
    web = child ? child : store->NewView();
    if (child) g_signal_connect(web, "authenticate", G_CALLBACK(Store::Authenticate), store.get());
    Bind();
}

void Page::Bind() {
    g_object_set_data(G_OBJECT(web), "og-page", this);
    gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(web));
    auto manager = webkit_web_view_get_user_content_manager(web);
    g_signal_connect(manager, "script-message-received::interaction",
                     G_CALLBACK(+[](WebKitUserContentManager*, WebKitJavascriptResult* result, Page* self) {
                         self->Message(Take(jsc_value_to_string(webkit_javascript_result_get_js_value(result))));
                     }),
                     this);
    webkit_user_content_manager_register_script_message_handler(manager, "interaction");
    g_signal_connect(window, "damage-event", G_CALLBACK(+[](GtkWidget*, GdkEvent*, Page* self) -> gboolean {
                         if (!self->dirty && self->visible && !self->paused) {
                             self->dirty = true;
                             Later([weak = self->weak_from_this()] {
                                 if (auto page = weak.lock()) page->Capture();
                             });
                         }
                         return FALSE;
                     }),
                     this);
    g_signal_connect(web, "notify::title", G_CALLBACK(+[](WebKitWebView* v, GParamSpec*, Page* self) {
                         self->Event("title", {}, Text(webkit_web_view_get_title(v)));
                     }),
                     this);
    g_signal_connect(web, "notify::estimated-load-progress", G_CALLBACK(+[](WebKitWebView* v, GParamSpec*, Page* self) {
                         self->Event("progress", std::to_string(static_cast<int>(
                                                     webkit_web_view_get_estimated_load_progress(v) * 100)));
                     }),
                     this);
    g_signal_connect(web, "load-changed", G_CALLBACK(+[](WebKitWebView* v, WebKitLoadEvent event, Page* self) {
                         auto uri = Text(webkit_web_view_get_uri(v));
                         if (event == WEBKIT_LOAD_STARTED) {
                             self->failed = false;
                             self->Event("started", {}, uri);
                         }
                         if (event != WEBKIT_LOAD_FINISHED || self->failed) return;
                         auto state = webkit_web_view_get_session_state(v);
                         auto bytes = webkit_web_view_session_state_serialize(state);
                         gsize size{};
                         auto data = static_cast<const guchar*>(g_bytes_get_data(bytes, &size));
                         {
                             std::lock_guard lock(self->mutex);
                             self->session = Take(g_base64_encode(data, size));
                         }
                         g_bytes_unref(bytes);
                         webkit_web_view_session_state_unref(state);
                         self->Event("title", {}, Text(webkit_web_view_get_title(v)));
                         self->Event("finished", {}, uri);
                         gtk_widget_queue_draw(GTK_WIDGET(v));
                     }),
                     this);
    g_signal_connect(
        web, "load-failed",
        G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent, const char* uri, GError* error, Page* self) -> gboolean {
            if (g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED) ||
                g_error_matches(error, WEBKIT_POLICY_ERROR,
                                WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE))
                self->failed = true;
            else
                self->Error(Text(uri), error->message);
            return TRUE;
        }),
        this);
    g_signal_connect(
        web, "decide-policy",
        G_CALLBACK(+[](WebKitWebView*, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type,
                       Page* self) -> gboolean {
            if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
                auto response = WEBKIT_RESPONSE_POLICY_DECISION(decision);
                auto info = webkit_response_policy_decision_get_response(response);
                auto headers = webkit_uri_response_get_http_headers(info);
                auto disposition = headers ? Text(soup_message_headers_get_one(headers, "Content-Disposition")) : "";
                if (!webkit_response_policy_decision_is_mime_type_supported(response) ||
                    !g_ascii_strncasecmp(disposition.c_str(), "attachment", 10)) {
                    base::JsonWriter w;
                    auto obj = w.Object();
                    w.AddString(obj, "url", Text(webkit_uri_response_get_uri(info)));
                    w.AddString(obj, "mime", Text(webkit_uri_response_get_mime_type(info)));
                    w.AddString(obj, "disposition", disposition);
                    w.AddUnsignedInteger(obj, "length", webkit_uri_response_get_content_length(info));
                    self->Event("download", {}, w.Serialize(obj));
                    webkit_policy_decision_ignore(decision);
                    return TRUE;
                }
                return FALSE;
            }
            auto action =
                webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
            auto url = Text(webkit_uri_request_get_uri(webkit_navigation_action_get_request(action)));
            if (!g_ascii_strncasecmp(url.c_str(), "file:", 5)) {
                webkit_policy_decision_ignore(decision);
                return TRUE;
            }
            if (webkit_navigation_action_get_navigation_type(action) == WEBKIT_NAVIGATION_TYPE_LINK_CLICKED ||
                (!url.starts_with("http:") && !url.starts_with("https:") && !url.starts_with("ogfile:") &&
                 !url.starts_with("ogcontent:") && !url.starts_with("data:") && !url.starts_with("about:") &&
                 !url.starts_with("blob:"))) {
                auto key = self->Key();
                self->decisions.emplace(key, WEBKIT_POLICY_DECISION(g_object_ref(decision)));
                self->Event("navigation", key, url, "main");
                return TRUE;
            }
            return FALSE;
        }),
        this);
    g_signal_connect(web, "script-dialog",
                     G_CALLBACK(+[](WebKitWebView* v, WebKitScriptDialog* dialog, Page* self) -> gboolean {
                         auto key = self->Key();
                         auto type = webkit_script_dialog_get_dialog_type(dialog);
                         auto message = Text(webkit_script_dialog_get_message(dialog));
                         self->dialogs.emplace(key, webkit_script_dialog_ref(dialog));
                         if (type == WEBKIT_SCRIPT_DIALOG_PROMPT) {
                             auto initial = Text(webkit_script_dialog_prompt_get_default_text(dialog));
                             if (message == "__ogplay_java_bridge__")
                                 self->Event("bridge", key, initial);
                             else if (message == "__ogplay_storage_seed__") {
                                 auto url = Text(webkit_web_view_get_uri(v));
                                 self->Event("storage-seed", key, url.substr(0, url.find('/', url.find(':') + 3)));
                             } else
                                 self->Event("dialog", key, "[" + Json(message) + "," + Json(initial) + "]", "3");
                         } else if (type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM)
                             self->Event("beforeunload", key, message, Text(webkit_web_view_get_uri(v)));
                         else
                             self->Event("dialog", key, message, type == WEBKIT_SCRIPT_DIALOG_ALERT ? "1" : "2");
                         return TRUE;
                     }),
                     this);
    g_signal_connect(web, "authenticate",
                     G_CALLBACK(+[](WebKitWebView*, WebKitAuthenticationRequest* request, Page* self) -> gboolean {
                         if (webkit_authentication_request_is_for_proxy(request)) return FALSE;
                         auto scheme = webkit_authentication_request_get_scheme(request);
                         if (scheme != WEBKIT_AUTHENTICATION_SCHEME_HTTP_BASIC &&
                             scheme != WEBKIT_AUTHENTICATION_SCHEME_HTTP_DIGEST) {
                             webkit_authentication_request_cancel(request);
                             return TRUE;
                         }
                         auto key = self->Key();
                         self->challenges.emplace(key, WEBKIT_AUTHENTICATION_REQUEST(g_object_ref(request)));
                         base::JsonWriter w;
                         auto obj = w.Object();
                         w.AddString(obj, "host", Text(webkit_authentication_request_get_host(request)));
                         w.AddString(obj, "realm", Text(webkit_authentication_request_get_realm(request)));
                         w.AddInteger(obj, "retry", webkit_authentication_request_is_retry(request));
                         self->Event("auth", key, w.Serialize(obj));
                         return TRUE;
                     }),
                     this);
    g_signal_connect(
        web, "create", G_CALLBACK(+[](WebKitWebView* opener, WebKitNavigationAction* action, Page* self) -> GtkWidget* {
            if (!self->multiple) return nullptr;
            auto child = self->store->NewView(opener);
            auto key = self->Key();
            g_object_ref_sink(child);
            self->children.emplace(key, child);
            self->Event("window", key, Text(webkit_uri_request_get_uri(webkit_navigation_action_get_request(action))),
                        webkit_navigation_action_is_user_gesture(action) ? "true" : "false");
            return GTK_WIDGET(g_object_ref(child));
        }),
        this);
    g_signal_connect(web, "close", G_CALLBACK(+[](WebKitWebView*, Page* self) { self->Event("close-window"); }), this);
    g_signal_connect(web, "permission-request",
                     G_CALLBACK(+[](WebKitWebView*, WebKitPermissionRequest* req, gpointer) -> gboolean {
                         webkit_permission_request_deny(req);
                         return TRUE;
                     }),
                     this);
    gtk_widget_show_all(window);
}

class Content final : public WebContent {
    std::shared_ptr<Page> page;

    template <class F>
    void Run(F fn, bool immediate = false) {
        Later([weak = std::weak_ptr(page), fn = std::move(fn), immediate]() mutable {
            if (auto p = weak.lock()) {
                if (immediate) {
                    fn(*p);
                    return;
                }
                p->commands.emplace_back([raw = p.get(), fn = std::move(fn)] { fn(*raw); });
                p->Drain();
            }
        });
    }

public:
    explicit Content(std::shared_ptr<Page> p) : page(std::move(p)) {}

    void Load(std::string url, std::string fields, std::optional<std::vector<std::byte>> post) override {
        Run([url, fields, post = std::move(post)](Page& p) {
            if (post || url.starts_with("file:") ||
                (!p.online && (url.starts_with("http:") || url.starts_with("https:")))) {
                p.Event("started", {}, url);
                p.Error(url, post ? "Unsupported POST" : "Navigation blocked");
                return;
            }
            p.Visit([&p, url, fields] {
                auto req = webkit_uri_request_new(url.c_str());
                if (auto headers = webkit_uri_request_get_http_headers(req)) {
                    std::istringstream input(fields);
                    for (std::string line; std::getline(input, line);) {
                        auto pos = line.find(':');
                        if (!pos || pos == line.npos || line.find('\r') != line.npos) continue;
                        auto name = line.substr(0, pos);
                        if (g_ascii_strncasecmp(name.c_str(), "Proxy-", 6) && g_ascii_strcasecmp(name.c_str(), "Host"))
                            soup_message_headers_replace(headers, name.c_str(), line.c_str() + pos + 1);
                    }
                }
                webkit_web_view_load_request(p.web, req);
                g_object_unref(req);
            });
        });
    }

    void LoadData(std::string base, std::vector<std::byte> data, std::string mime, std::string encoding) override {
        Run([base, data = std::move(data), mime, encoding](Page& p) {
            p.Visit([&p, base, data, mime, encoding] {
                auto bytes = g_bytes_new(data.data(), data.size());
                webkit_web_view_load_bytes(p.web, bytes, mime.empty() ? "text/html" : mime.c_str(),
                                           encoding.empty() ? "UTF-8" : encoding.c_str(),
                                           base.empty() || base.starts_with("file:") ? "about:blank" : base.c_str());
                g_bytes_unref(bytes);
            });
        });
    }

    void Script(std::string source, std::string id) override {
        Run([source = std::move(source), id](Page& p) {
            p.busy = true;
            webkit_web_view_evaluate_javascript(
                p.web, source.c_str(), static_cast<gssize>(source.size()), nullptr, nullptr, nullptr, Finish,
                new Async([weak = p.weak_from_this(), id](auto o, auto r) {
                    auto value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(o), r, nullptr);
                    if (auto s = weak.lock()) {
                        if (!id.empty()) {
                            auto text = value ? Take(jsc_value_to_json(value, 0)) : "";
                            s->Event("script", id, text.empty() ? "null" : text);
                        }
                        s->busy = false;
                        s->Drain();
                    }
                    if (value) g_object_unref(value);
                }));
        });
    }

    void Configure(int width, int height, float density, bool visible, bool js, std::string agent,
                   std::string document) override {
        Run([=](Page& p) {
            p.width = std::max(1, width);
            p.height = std::max(1, height);
            p.visible = visible;
            auto settings = webkit_web_view_get_settings(p.web);
            webkit_settings_set_enable_javascript(settings, js);
            webkit_settings_set_user_agent(settings, agent.empty() ? nullptr : agent.c_str());
            gtk_widget_set_size_request(GTK_WIDGET(p.web), p.width, p.height);
            gtk_window_resize(GTK_WINDOW(p.window), p.width, p.height);
            auto scale = density > 0 ? density : 1.f;
            p.density = scale;
            webkit_web_view_set_zoom_level(p.web, p.density * p.zoom);
            auto manager = webkit_web_view_get_user_content_manager(p.web);
            webkit_user_content_manager_remove_all_scripts(manager);
            // Synthetic GDK touch events reach DOM listeners but GtkOffscreenWindow
            // lacks a touchscreen gesture controller. Respect page cancellation.
            static constexpr auto drag = R"JS(
   (() => {
    let target, start, last, moved, blocked, distance;
    const spacing=e=>Math.hypot(e.touches[0].clientX-e.touches[1].clientX,e.touches[0].clientY-e.touches[1].clientY);
    for(const p of [window,document,HTMLElement.prototype])for(const type of ['touchstart','touchmove','touchend','touchcancel']){
      if(('on'+type) in p)continue;
      const handlers=new WeakMap();
      Object.defineProperty(p,'on'+type,{configurable:true,get(){return handlers.get(this)||null},set(fn){
        const old=handlers.get(this);if(old)this.removeEventListener(type,old);
        if(typeof fn==='function'){handlers.set(this,fn);this.addEventListener(type,fn)}else handlers.delete(this)
      }});
    }
    addEventListener('touchend',e=>{
      if(!window.__ogplayCancel)return;
      window.__ogplayCancel=false;e.preventDefault();e.stopImmediatePropagation();
      const cancel=new Event('touchcancel',{bubbles:true});
      for(const name of ['touches','changedTouches','targetTouches'])Object.defineProperty(cancel,name,{value:e[name]});
      e.target.dispatchEvent(cancel);
    },{capture:true,passive:false});
    addEventListener('touchstart', e => {
      if(e.touches.length===2){distance=spacing(e);moved=true;blocked ||= e.defaultPrevented;return}
      target=e.target;start=last=e.touches[0];moved=false;blocked=e.defaultPrevented;
    });
    addEventListener('touchmove', e => {
      if(!target || (blocked ||= e.defaultPrevented)) return;
      if(e.touches.length===2){
       const next=spacing(e);
       if(distance&&next)window.webkit.messageHandlers.interaction.postMessage(JSON.stringify({type:'pinch',ratio:next/distance}));
       distance=next;return;
      }
      if(e.touches.length!==1)return;
      const t=e.touches[0];
      if(!moved && Math.hypot(t.clientX-start.clientX,t.clientY-start.clientY)<=8)return;
      moved=true;
      let x=last.clientX-t.clientX,y=last.clientY-t.clientY;last=t;
      for(let node=target;node;node=node.parentElement){
        const style=getComputedStyle(node);
        if(!/auto|scroll/.test(style.overflowX+style.overflowY))continue;
        const left=node.scrollLeft,top=node.scrollTop;
        node.scrollBy(x,y);x-=node.scrollLeft-left;y-=node.scrollTop-top;
      }
      window.scrollBy(x,y);
    });
    addEventListener('touchend',e=>{if(moved||blocked)e.preventDefault();target=null},{passive:false});
    addEventListener('touchcancel',()=>{target=null});
   })();
   )JS";
            auto code = "Object.defineProperty(window,'devicePixelRatio',{get:()=>" + std::to_string(scale) + "});" +
                        drag + document;
            auto script = webkit_user_script_new(code.c_str(), WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                 WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
            webkit_user_content_manager_add_script(manager, script);
            webkit_user_script_unref(script);
            p.dirty = false;
            gtk_widget_queue_draw(GTK_WIDGET(p.web));
        });
    }

    void Background(std::uint32_t argb) override {
        Run([argb](Page& p) {
            GdkRGBA color{((argb >> 16) & 255) / 255., ((argb >> 8) & 255) / 255., (argb & 255) / 255.,
                          (argb >> 24) / 255.};
            webkit_web_view_set_background_color(p.web, &color);
        });
    }

    void Focus(bool focused) override {
        Run([focused](Page& p) { gtk_window_set_focus(GTK_WINDOW(p.window), focused ? GTK_WIDGET(p.web) : nullptr); });
    }

    bool SupportsTouch() const override { return true; }

    void Touch(const WebTouchEvent& sample) override {
        Run([sample](Page& p) {
            if (sample.phase == WebTouchPhase::cancel)
                webkit_web_view_evaluate_javascript(p.web, "window.__ogplayCancel=true", -1, nullptr, nullptr, nullptr,
                                                    nullptr, nullptr);
            auto widget = GTK_WIDGET(p.web);
            auto window = gtk_widget_get_window(widget);
            if (!window) return;
            auto device = gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_window_get_display(window)));
            for (size_t i = 0; i < sample.points.size(); ++i) {
                if ((sample.phase == WebTouchPhase::down || sample.phase == WebTouchPhase::up) &&
                    i != sample.changed_index)
                    continue;
                auto& point = sample.points[i];
                auto xy = std::pair{point.x, point.y};
                if (sample.phase == WebTouchPhase::move && p.positions.contains(point.id) &&
                    p.positions[point.id] == xy)
                    continue;
                if (sample.phase == WebTouchPhase::up || sample.phase == WebTouchPhase::cancel)
                    p.positions.erase(point.id);
                else
                    p.positions[point.id] = xy;
                auto event = gdk_event_new(sample.phase == WebTouchPhase::down     ? GDK_TOUCH_BEGIN
                                           : sample.phase == WebTouchPhase::up     ? GDK_TOUCH_END
                                           : sample.phase == WebTouchPhase::cancel ? GDK_TOUCH_CANCEL
                                                                                   : GDK_TOUCH_UPDATE);
                auto& touch = event->touch;
                touch.window = GDK_WINDOW(g_object_ref(window));
                touch.send_event = TRUE;
                touch.time = static_cast<guint>(Clock::SteadyTimestampNs() / 1000000);
                touch.x = touch.x_root = point.x;
                touch.y = touch.y_root = point.y;
                touch.sequence = reinterpret_cast<GdkEventSequence*>(static_cast<uintptr_t>(point.id) + 1);
                touch.emulating_pointer = i == 0;
                gdk_event_set_device(event, device);
                gtk_widget_event(widget, event);
                gdk_event_free(event);
            }
        });
    }

    void Pointer(int action, float x, float y) override {
        Touch({action == 0   ? WebTouchPhase::down
               : action == 1 ? WebTouchPhase::up
               : action == 2 ? WebTouchPhase::move
                             : WebTouchPhase::cancel,
               0,
               0,
               {{0, x, y, 1}}});
    }

    void NavigationDecision(std::string id, bool allow) override {
        Run(
            [id, allow](Page& p) {
                auto node = p.decisions.extract(id);
                if (node.empty()) return;
                auto decision = node.mapped();
                if (allow) {
                    auto action = webkit_navigation_policy_decision_get_navigation_action(
                        WEBKIT_NAVIGATION_POLICY_DECISION(decision));
                    auto url = Text(webkit_uri_request_get_uri(webkit_navigation_action_get_request(action)));
                    if (!p.history.empty()) p.history.resize(p.current + 1);
                    p.current = p.history.size();
                    p.history.push_back([&p, url] { webkit_web_view_load_uri(p.web, url.c_str()); });
                    webkit_policy_decision_use(decision);
                } else
                    webkit_policy_decision_ignore(decision);
                g_object_unref(decision);
            },
            true);
    }

    void Reply(std::string id, std::optional<std::string> value) override {
        Run(
            [id, value](Page& p) {
                if (auto child = p.children.extract(id); !child.empty()) {
                    gtk_widget_destroy(GTK_WIDGET(child.mapped()));
                    g_object_unref(child.mapped());
                    return;
                }
                if (auto challenge = p.challenges.extract(id); !challenge.empty()) {
                    auto request = challenge.mapped();
                    base::JsonParseError error;
                    auto pair = base::JsonDocument::ParseStrict(value.value_or(""), error);
                    if (pair && pair->Root().IsArray() && pair->Root().Size() == 2 &&
                        pair->Root().Element(0)->IsString() && pair->Root().Element(1)->IsString()) {
                        auto user = std::string(*pair->Root().Element(0)->String());
                        auto password = std::string(*pair->Root().Element(1)->String());
                        auto credential =
                            webkit_credential_new(user.c_str(), password.c_str(), WEBKIT_CREDENTIAL_PERSISTENCE_NONE);
                        webkit_authentication_request_authenticate(request, credential);
                        webkit_credential_free(credential);
                    } else
                        webkit_authentication_request_cancel(request);
                    g_object_unref(request);
                    return;
                }
                auto node = p.dialogs.extract(id);
                if (node.empty()) return;
                auto dialog = node.mapped();
                auto type = webkit_script_dialog_get_dialog_type(dialog);
                if (type == WEBKIT_SCRIPT_DIALOG_PROMPT && value)
                    webkit_script_dialog_prompt_set_text(dialog, value->c_str());
                if (type == WEBKIT_SCRIPT_DIALOG_CONFIRM || type == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM)
                    webkit_script_dialog_confirm_set_confirmed(dialog, value.has_value());
                webkit_script_dialog_close(dialog);
                webkit_script_dialog_unref(dialog);
            },
            true);
    }

    void Resource(std::string id, std::string mime, std::string encoding,
                  std::optional<std::vector<std::byte>> data) override {
        Run(
            [id, mime, encoding, data = std::move(data)](Page& p) {
                auto node = p.requests.extract(id);
                if (node.empty()) return;
                auto req = node.mapped();
                if (!data)
                    Missing(req);
                else {
                    auto bytes = g_bytes_new(data->data(), data->size());
                    auto stream = g_memory_input_stream_new_from_bytes(bytes);
                    auto type = mime + (encoding.empty() ? "" : "; charset=" + encoding);
                    webkit_uri_scheme_request_finish(req, stream, static_cast<gint64>(data->size()), type.c_str());
                    g_object_unref(stream);
                    g_bytes_unref(bytes);
                }
                g_object_unref(req);
            },
            true);
    }

    void Stop() override {
        Run([](Page& p) { webkit_web_view_stop_loading(p.web); }, true);
    }

    void Pause(bool paused) override {
        Run([paused](Page& p) {
            p.paused = paused;
            if (!paused) {
                p.dirty = false;
                gtk_widget_queue_draw(GTK_WIDGET(p.web));
            }
        });
    }

    void Navigate(int steps) override {
        Run([steps](Page& p) {
            auto index = static_cast<std::int64_t>(p.current) + steps;
            if (index >= 0 && static_cast<size_t>(index) < p.history.size()) {
                p.current = static_cast<size_t>(index);
                p.AfterAuthentication(p.history[p.current]);
            } else if (!steps)
                webkit_web_view_reload(p.web);
            else if (auto item =
                         webkit_back_forward_list_get_nth_item(webkit_web_view_get_back_forward_list(p.web), steps))
                webkit_web_view_go_to_back_forward_list_item(p.web, item);
        });
    }

    std::string SessionState() override {
        std::lock_guard lock(page->mutex);
        return page->session;
    }

    void RestoreSession(std::string state) override {
        Run([state](Page& p) {
            gsize size{};
            auto data = g_base64_decode(state.c_str(), &size);
            auto bytes = g_bytes_new_take(data, size);
            auto session = webkit_web_view_session_state_new(bytes);
            g_bytes_unref(bytes);
            if (!session) {
                p.Error({}, "Invalid session");
                return;
            }
            webkit_web_view_restore_session_state(p.web, session);
            webkit_web_view_session_state_unref(session);
            if (auto item = webkit_back_forward_list_get_current_item(webkit_web_view_get_back_forward_list(p.web)))
                webkit_web_view_go_to_back_forward_list_item(p.web, item);
        });
    }

    void DataCommand(std::string command, std::string id) override {
        Run([command, id](Page& p) {
            if (command == "multipleWindows")
                p.multiple = id == "true";
            else if (command == "pinchZoom")
                p.pinch = id == "true";
            else if (command == "autoWindows")
                webkit_settings_set_javascript_can_open_windows_automatically(webkit_web_view_get_settings(p.web),
                                                                              id == "true");
            else if (command == "clearCache")
                webkit_web_context_clear_cache(p.store->context);
            else if (command == "archive")
                p.Event("archive", id);
        });
    }

    void AdoptWindow(WebContent& opener, std::string id) override {
        auto parent = dynamic_cast<Content*>(&opener);
        if (!parent) return;
        Run(
            [source = parent->page, id](Page& p) {
                auto node = source->children.extract(id);
                if (node.empty()) return;
                auto child = node.mapped();
                if (p.store == source->store) {
                    p.Unbind();
                    p.Init(child);
                } else
                    gtk_widget_destroy(GTK_WIDGET(child));
                g_object_unref(child);
            },
            true);
    }

    void SetEventWake(Action wake) override {
        bool pending;
        {
            std::lock_guard lock(page->mutex);
            page->wake = wake;
            pending = !page->events.empty();
        }
        if (pending && wake) wake();
    }

    std::optional<WebContentEvent> Poll() override {
        std::lock_guard lock(page->mutex);
        if (page->events.empty()) return {};
        auto event = std::move(page->events.front());
        page->events.pop_front();
        return event;
    }

    void RecycleFrame(WebContentFrame frame) override {
        std::lock_guard lock(page->mutex);
        page->recycled = std::move(frame.argb);
    }

    std::optional<WebContentFrame> TakeFrame() override {
        std::lock_guard lock(page->mutex);
        return std::exchange(page->frame, {});
    }
};
}  // namespace

bool WebContentProxySupported() {
    return true;
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory, WebContentProxy proxy) {
    return OnUi(new Store(std::move(directory), std::move(proxy)));
}

std::shared_ptr<WebContentStorage> CreateWebContentStorage(std::string directory) {
    return CreateWebContentStorage(std::move(directory), {});
}

std::unique_ptr<WebContent> CreateWebContent(bool online, std::shared_ptr<WebContentStorage> storage,
                                             WebContentProxy proxy) {
    if (online && !proxy.port) return {};
    if (!storage) storage = CreateWebContentStorage({}, proxy);
    auto store = std::dynamic_pointer_cast<Store>(storage);
    if (!store || store->proxy.realm != proxy.realm) return {};
    auto promise = std::make_shared<std::promise<std::shared_ptr<Page>>>();
    auto future = promise->get_future();
    Later([store, online, promise] {
        store->Ensure([weak = std::weak_ptr(store), online, promise](bool ok) {
            auto s = weak.lock();
            if (!ok || !s) {
                promise->set_value({});
                return;
            }
            auto page = OnUi(new Page);
            page->online = online;
            page->store = s;
            page->Init();
            promise->set_value(page);
        });
    });
    auto start = Clock::SteadyTimestampNs();
    while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
        PumpWebContentEvents();
        if (Clock::SteadyTimestampNs() - start > 30000000000ULL) return {};
    }
    auto page = future.get();
    if (!page) return {};
    return std::make_unique<Content>(std::move(page));
}

void PumpWebContentEvents() {
    if (!active || !Main()) return;
    for (int i = 0; i < 16 && g_main_context_iteration(nullptr, FALSE); ++i) {
    }
}

void WaitHostEvents(std::uint64_t ns, bool shortWait) {
    if (!active || !Main()) {
        SleepPreciseNs(ns);
        return;
    }
    auto start = Clock::SteadyTimestampNs();
    for (;;) {
        auto elapsed = Clock::SteadyTimestampNs() - start;
        if (elapsed >= ns) return;
        auto left = ns - elapsed;
        if (left <= 1500000) {
            if (shortWait) PumpWebContentEvents();
            elapsed = Clock::SteadyTimestampNs() - start;
            if (elapsed < ns) SleepPreciseNs(ns - elapsed);
            return;
        }
        PumpWebContentEvents();
        elapsed = Clock::SteadyTimestampNs() - start;
        if (elapsed < ns) SleepPreciseNs(std::min<std::uint64_t>(4000000, ns - elapsed));
    }
}
}  // namespace ogplay::hal
