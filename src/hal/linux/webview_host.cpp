#define WEBVIEW_HEADER
#include <webview/webview.h>
#include <webkit2/webkit2.h>
#include <libayatana-appindicator/app-indicator.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <stdexcept>
#include <utility>

#include "ogplay/app/json.h"
#include "ogplay/app/logging.h"
#include "ogplay/hal/webview_host.h"
#include "game_icons.h"

namespace ogplay::hal {
namespace {
void Check(webview_error_t status) {
    if (!WEBVIEW_SUCCEEDED(status)) throw std::runtime_error("WebKitGTK operation failed: " + std::to_string(status));
}

struct Unref {
    void operator()(gpointer object) const { g_object_unref(object); }
};

template <typename T>
using Object = std::unique_ptr<T, Unref>;
using Path = std::filesystem::path;
using Selection = std::optional<Path>;

struct Window final {
    std::string url;
    GtkWidget* widget{};
    webview_t view{};
    bool closed{}, hide_on_close{};

    ~Window() {
        if (view) webview_destroy(view);
        if (widget) gtk_widget_destroy(widget);
    }

    WebKitWebView* Browser() const {
        return WEBKIT_WEB_VIEW(webview_get_native_handle(view, WEBVIEW_NATIVE_HANDLE_KIND_BROWSER_CONTROLLER));
    }

    static gboolean Decide(WebKitWebView*, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type,
                           gpointer data) {
        if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
        if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
            auto* action =
                webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
            const auto* uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
            if (uri &&
                std::string_view(uri).substr(0, std::string_view(uri).find('#')) == static_cast<Window*>(data)->url)
                return FALSE;
        }
        webkit_policy_decision_ignore(decision);
        return TRUE;
    }

    void Create(WebKitWebContext* context, std::string address, const std::string& title) {
        url = std::move(address);
        widget = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        g_object_set_data(G_OBJECT(widget), "ogplay-web-context", context);
        view = webview_create(0, widget);
        if (!view) throw std::runtime_error("Cannot create WebKitGTK view");
        gtk_window_set_title(GTK_WINDOW(widget), title.c_str());
        gtk_widget_set_size_request(widget, 960, 640);
        gtk_window_set_default_size(GTK_WINDOW(widget), 1280, 800);
        g_signal_connect(Browser(), "decide-policy", G_CALLBACK(Decide), this);
        // The upstream engine borrows our GtkWindow. Tear down the engine before its parent.
        g_signal_connect(widget, "delete-event",
                         G_CALLBACK(+[](GtkWidget* window, GdkEvent*, gpointer data) -> gboolean {
                             auto& owner = *static_cast<Window*>(data);
                             if (!owner.hide_on_close) owner.closed = true;
                             gtk_widget_hide(window);
                             return TRUE;
                         }),
                         this);
    }

    void Show() {
        Check(webview_navigate(view, url.c_str()));
        gtk_widget_show_all(widget);
        gtk_window_present(GTK_WINDOW(widget));
    }
};

// The watcher can be running without a panel. Only hide once both the panel
// and our own indicator registration have been confirmed.
class Tray final {
public:
    explicit Tray(Window& window) : window_(window) {}

    ~Tray() {
        if (watcher_) g_signal_handlers_disconnect_by_data(watcher_.get(), this);
        if (indicator_) {
            g_signal_handlers_disconnect_by_data(indicator_.get(), this);
            g_signal_handlers_disconnect_by_data(show_, this);
            g_signal_handlers_disconnect_by_data(quit_, this);
            app_indicator_set_status(indicator_.get(), APP_INDICATOR_STATUS_PASSIVE);
        }
    }

    static std::shared_ptr<Tray> Start(Window& window, const WebViewShellText& text, const Path& icon) {
        auto tray = std::make_shared<Tray>(window);
        tray->icon_ = icon;
        tray->SetText(text);
        // Never block the GTK thread on another process, even during startup.
        g_dbus_proxy_new_for_bus(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, nullptr,
                                 "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
                                 "org.kde.StatusNotifierWatcher", nullptr, Ready, new std::weak_ptr<Tray>(tray));
        return tray;
    }

    void SetText(const WebViewShellText& text) {
        show_text_ = text.tray_show;
        quit_text_ = text.tray_quit;
        if (indicator_) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(show_), show_text_.c_str());
            gtk_menu_item_set_label(GTK_MENU_ITEM(quit_), quit_text_.c_str());
        }
    }

private:
    static void Ready(GObject*, GAsyncResult* result, gpointer data) {
        std::unique_ptr<std::weak_ptr<Tray>> pending(static_cast<std::weak_ptr<Tray>*>(data));
        Object<GDBusProxy> proxy(g_dbus_proxy_new_for_bus_finish(result, nullptr));
        auto self = pending->lock();
        if (!self || !proxy) return;
        self->watcher_ = std::move(proxy);
        auto* watcher = self->watcher_.get();
        g_signal_connect(
            watcher, "g-properties-changed",
            G_CALLBACK(+[](GDBusProxy*, GVariant* changes, const gchar* const* invalidated, gpointer user) {
                // Some panels only signal host changes. An unrelated item update must not
                // overwrite that signal with the proxy's stale cached host property.
                constexpr auto property = "IsStatusNotifierHostRegistered";
                gboolean present{};
                if (g_variant_lookup(changes, property, "b", &present))
                    static_cast<Tray*>(user)->SetHost(present);
                else if (g_strv_contains(invalidated, property))
                    static_cast<Tray*>(user)->SetHost(false);
            }),
            self.get());
        g_signal_connect(watcher, "notify::g-name-owner", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer user) {
                             static_cast<Tray*>(user)->ReadHost();
                         }),
                         self.get());
        g_signal_connect(watcher, "g-signal",
                         G_CALLBACK(+[](GDBusProxy*, const gchar*, const gchar* signal, GVariant*, gpointer user) {
                             auto& tray = *static_cast<Tray*>(user);
                             if (g_str_equal(signal, "StatusNotifierHostRegistered")) tray.SetHost(true);
                             if (g_str_equal(signal, "StatusNotifierHostUnregistered")) tray.SetHost(false);
                         }),
                         self.get());
        self->ReadHost();
    }

    void ReadHost() {
        auto* value = g_dbus_proxy_get_cached_property(watcher_.get(), "IsStatusNotifierHostRegistered");
        SetHost(value && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(value));
        if (value) g_variant_unref(value);
    }

    void SetHost(bool available) {
        if (host_ == available) return;
        host_ = available;
        if (host_ && !indicator_) {
            indicator_.reset(app_indicator_new("ogplay", icon_.c_str(), APP_INDICATOR_CATEGORY_APPLICATION_STATUS));
            if (!indicator_) return;
            auto* menu = gtk_menu_new();
            show_ = gtk_menu_item_new_with_label(show_text_.c_str());
            quit_ = gtk_menu_item_new_with_label(quit_text_.c_str());
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), show_);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), quit_);
            gtk_widget_show_all(menu);
            g_signal_connect(show_, "activate",
                             G_CALLBACK(+[](GtkMenuItem*, gpointer data) { static_cast<Tray*>(data)->Restore(); }),
                             this);
            g_signal_connect(quit_, "activate", G_CALLBACK(+[](GtkMenuItem*, gpointer data) {
                                 static_cast<Tray*>(data)->window_.closed = true;
                             }),
                             this);
            g_signal_connect(indicator_.get(), APP_INDICATOR_SIGNAL_CONNECTION_CHANGED,
                             G_CALLBACK(+[](AppIndicator*, gboolean connected, gpointer data) {
                                 auto& tray = *static_cast<Tray*>(data);
                                 tray.connected_ = connected;
                                 tray.Update();
                             }),
                             this);
            app_indicator_set_title(indicator_.get(), "OGPlay");
            app_indicator_set_menu(indicator_.get(), GTK_MENU(menu));
        }
        if (indicator_)
            app_indicator_set_status(indicator_.get(),
                                     host_ ? APP_INDICATOR_STATUS_ACTIVE : APP_INDICATOR_STATUS_PASSIVE);
        Update();
    }

    void Update() {
        window_.hide_on_close = host_ && connected_;
        if (!window_.hide_on_close && !gtk_widget_get_visible(window_.widget)) Restore();
    }

    void Restore() {
        if (window_.closed) return;
        gtk_widget_show(window_.widget);
        gtk_window_deiconify(GTK_WINDOW(window_.widget));
        gtk_window_present(GTK_WINDOW(window_.widget));
    }

    Window& window_;
    Path icon_;
    std::string show_text_, quit_text_;
    Object<GDBusProxy> watcher_;
    Object<AppIndicator> indicator_;
    GtkWidget *show_{}, *quit_{};
    bool host_{}, connected_{};
};

class NativeWebView final : public WebViewHost {
    using Windows = std::map<std::string, std::unique_ptr<Window>, std::less<>>;

public:
    NativeWebView(WebViewHostOptions options, WebViewHostCallbacks callbacks, app::Logger& logger)
        : options_(std::move(options)), callbacks_(std::move(callbacks)), logger_(logger) {}

    GameIconRegistry* GameIcons() override { return &game_icons_; }

    int Run() override {
        if (!std::filesystem::is_regular_file(options_.document) ||
            !std::filesystem::is_regular_file(options_.document.parent_path() / "manifest.json"))
            throw std::runtime_error("GUI Web UI is missing; build webui and stage data/webui/gui");
        if (!gtk_init_check(nullptr, nullptr)) throw std::runtime_error("Cannot initialize GTK");
        const auto icon = std::filesystem::absolute(options_.document).parent_path().parent_path().parent_path() /
                          "branding/ogplay-256.png";
        gtk_window_set_default_icon_from_file(icon.c_str(), nullptr);
        const auto profile = std::filesystem::absolute(options_.user_data_directory) / "WebKitGTK";
        Object<WebKitWebsiteDataManager> manager(
            webkit_website_data_manager_new("base-data-directory", (profile / "data").c_str(), "base-cache-directory",
                                            (profile / "cache").c_str(), nullptr));
        context_.reset(webkit_web_context_new_with_website_data_manager(manager.get()));
        std::unique_ptr<char, decltype(&g_free)> uri(
            g_filename_to_uri(std::filesystem::absolute(options_.document).c_str(), nullptr, nullptr), g_free);
        if (!uri) throw std::runtime_error("Invalid launcher document path");
        main_.Create(context_.get(), uri.get(), "OGPlay");
        if (auto* app = g_application_get_default(); GTK_IS_APPLICATION(app))
            gtk_window_set_application(GTK_WINDOW(main_.widget), GTK_APPLICATION(app));
        g_signal_connect(main_.Browser(), "web-process-terminated",
                         G_CALLBACK(+[](WebKitWebView*, WebKitWebProcessTerminationReason, gpointer data) {
                             static_cast<NativeWebView*>(data)->failure_ =
                                 std::make_exception_ptr(std::runtime_error("Launcher WebKit process terminated"));
                         }),
                         this);
        Check(webview_bind(main_.view, "rpc", Rpc, this));
        Check(webview_init(
            main_.view,
            ("window.__ogplaySmoke=" + std::to_string(options_.smoke_responses.value_or(0)) + ";").c_str()));
        main_.Show();
        if (!options_.smoke_responses && gtk_window_get_application(GTK_WINDOW(main_.widget)))
            tray_ = Tray::Start(main_, options_.shell_text, icon);
        const auto timer = g_timeout_add(100, Tick, this);
        while ((!main_.closed && !failure_) || capturing_)
            g_main_context_iteration(nullptr, TRUE);
        g_source_remove(timer);
        tray_.reset();
        // Unbind before draining replies already dispatched by webview_return.
        // Their queued closures still refer to the GTK engine.
        main_.closed = true;
        Check(webview_unbind(main_.view, "rpc"));
        bool drained = false;
        Check(webview_dispatch(main_.view, [](webview_t, void* done) { *static_cast<bool*>(done) = true; }, &drained));
        while (!drained)
            g_main_context_iteration(nullptr, TRUE);
        if (failure_) std::rethrow_exception(failure_);
        if (options_.smoke_responses && !captured_) throw std::runtime_error("GUI smoke did not complete");
        logger_.Write(app::LogLevel::info, "frontend.gui", "WebView shell stopped", {},
                      {{"library_list_calls", lists_}});
        return 0;
    }

    void Evaluate(std::string_view script) override { Check(webview_eval(main_.view, std::string(script).c_str())); }

    void RecordSmokeResponse() override { ++lists_; }

    void SetShellText(const WebViewShellText& text) override {
        if (tray_) tray_->SetText(text);
    }

    void Minimize() override { gtk_window_iconify(GTK_WINDOW(main_.widget)); }

    void OpenDashboard(std::string_view instance, std::uint16_t port) override {
        Open(dashboards_, instance, port, "/dash/", "OGPlay Dashboard · " + std::string(instance), {});
    }

    void CloseDashboard(std::string_view instance) override { dashboards_.erase(std::string(instance)); }

    void OpenKeyEditor(std::string_view instance, std::uint16_t port, std::string_view token,
                       std::string_view title) override {
        if (token.size() < 16 ||
            !std::all_of(token.begin(), token.end(), [](unsigned char c) { return std::isxdigit(c); }))
            throw std::invalid_argument("key editor token must be hexadecimal");
        Open(editors_, instance, port, "/controls/", std::string(title),
             "sessionStorage.setItem('ogplay.controls.token','" + std::string(token) + "')");
    }

    void CloseKeyEditor(std::string_view instance) override { editors_.erase(std::string(instance)); }

    std::future<Selection> PickPath(bool directory, std::string_view title,
                                    std::span<const std::string_view> extensions) override {
        if (picker_) throw std::runtime_error("File chooser already open");
        picker_.reset(gtk_file_chooser_native_new(
            std::string(title).c_str(), GTK_WINDOW(main_.widget),
            directory ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN, nullptr, nullptr));
        if (!directory) {
            auto* filter = gtk_file_filter_new();
            std::string name;
            for (const auto extension : extensions) {
                name.append(name.empty() ? "" : ", ").append(extension);
                // Patterns are case sensitive: *.[aA][pP][kK].
                std::string pattern = "*.";
                for (const char c : extension) {
                    const auto upper = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    if (upper == c)
                        pattern.push_back(c);
                    else
                        pattern.append({'[', c, upper, ']'});
                }
                gtk_file_filter_add_pattern(filter, pattern.c_str());
            }
            gtk_file_filter_set_name(filter, name.c_str());
            gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(picker_.get()), filter);
        }
        selection_ = {};
        auto result = selection_.get_future();
        g_signal_connect(picker_.get(), "response", G_CALLBACK(Selected), this);
        gtk_native_dialog_show(GTK_NATIVE_DIALOG(picker_.get()));
        return result;
    }

    std::future<Selection> SavePath(std::string_view name, std::string_view title) override {
        if (picker_) throw std::runtime_error("File chooser already open");
        picker_.reset(gtk_file_chooser_native_new(std::string(title).c_str(), GTK_WINDOW(main_.widget),
                                                  GTK_FILE_CHOOSER_ACTION_SAVE, nullptr, nullptr));
        gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(picker_.get()), TRUE);
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(picker_.get()), std::string(name).c_str());
        selection_ = {};
        auto result = selection_.get_future();
        g_signal_connect(picker_.get(), "response", G_CALLBACK(Selected), this);
        gtk_native_dialog_show(GTK_NATIVE_DIALOG(picker_.get()));
        return result;
    }

private:
    static void Selected(GtkNativeDialog* dialog, gint response, gpointer data) noexcept {
        auto& self = *static_cast<NativeWebView*>(data);
        try {
            std::unique_ptr<char, decltype(&g_free)> file(
                response == GTK_RESPONSE_ACCEPT ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog)) : nullptr,
                g_free);
            self.selection_.set_value(file ? Selection(file.get()) : std::nullopt);
        } catch (...) {
            self.selection_.set_exception(std::current_exception());
        }
        self.picker_.reset();
    }

    void Open(Windows& windows, std::string_view instance, std::uint16_t port, const char* path,
              const std::string& title, const std::string& script) {
        if (!port || instance.empty()) throw std::invalid_argument("Window instance and port are required");
        const auto url = "http://127.0.0.1:" + std::to_string(port) + path;
        const auto existing = windows.find(instance);
        if (existing != windows.end() && !existing->second->closed && existing->second->url == url) {
            auto* widget = GTK_WINDOW(existing->second->widget);
            gtk_window_deiconify(widget);
            gtk_window_present(widget);
            return;
        }
        auto window = std::make_unique<Window>();
        window->Create(context_.get(), url, title);
        if (!script.empty()) {
            const auto init = "if(location.origin+location.pathname==='" + url + "')" + script;
            Check(webview_init(window->view, init.c_str()));
        }
        window->Show();
        windows.insert_or_assign(std::string(instance), std::move(window));
    }

    static void Rpc(const char* id, const char* args, void* data) noexcept {
        auto& self = *static_cast<NativeWebView*>(data);
        if (self.main_.closed) return;
        try {
            app::JsonParseError error;
            auto document = app::JsonDocument::ParseStrict(args, error);
            const auto root = document ? document->Root() : app::JsonValue{};
            const auto arg = root.Element(0);
            const auto text = arg ? arg->String() : std::nullopt;
            if (!root.IsArray() || root.Size() != 1 || !text)
                throw std::invalid_argument("rpc requires one JSON string");
            const auto response = self.callbacks_.request(*text);
            Check(webview_return(self.main_.view, id, 0, response.c_str()));
        } catch (const std::exception& error) {
            app::JsonWriter writer;
            const auto result = writer.Object();
            writer.AddString(result, "message", error.what());
            writer.AddString(result, "next_step_id", self.options_.rpc_failure_next_step);
            static_cast<void>(webview_return(self.main_.view, id, 1, writer.Serialize(result).c_str()));
        }
    }

    static void Snapshot(GObject* source, GAsyncResult* result, gpointer data) {
        auto& self = *static_cast<NativeWebView*>(data);
        auto* surface = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), result, nullptr);
        if (surface) {
            self.captured_ =
                cairo_surface_write_to_png(surface, self.options_.smoke_image.c_str()) == CAIRO_STATUS_SUCCESS;
            cairo_surface_destroy(surface);
        }
        self.capturing_ = false;
        self.main_.closed = true;
    }

    static gboolean Tick(gpointer data) noexcept {
        auto& self = *static_cast<NativeWebView*>(data);
        try {
            const auto closed = [](const auto& item) { return item.second->closed; };
            std::erase_if(self.dashboards_, closed);
            std::erase_if(self.editors_, closed);
            self.callbacks_.poll();
            if (self.options_.smoke_responses && self.lists_ >= *self.options_.smoke_responses && !self.capturing_) {
                self.capturing_ = true;
                webkit_web_view_get_snapshot(self.main_.Browser(), WEBKIT_SNAPSHOT_REGION_VISIBLE,
                                             WEBKIT_SNAPSHOT_OPTIONS_NONE, nullptr, Snapshot, &self);
            }
        } catch (...) {
            self.failure_ = std::current_exception();
        }
        return G_SOURCE_CONTINUE;
    }

    WebViewHostOptions options_;
    WebViewHostCallbacks callbacks_;
    app::Logger& logger_;
    LinuxGameIcons game_icons_{options_.user_data_directory, logger_};
    Object<WebKitWebContext> context_;
    Window main_;
    std::shared_ptr<Tray> tray_;
    Windows dashboards_, editors_;
    std::promise<Selection> selection_;
    Object<GtkFileChooserNative> picker_;
    std::exception_ptr failure_;
    std::uint64_t lists_{};
    bool capturing_{}, captured_{};
};
}  // namespace

std::unique_ptr<WebViewHost> CreateWebViewHost(WebViewHostOptions options, WebViewHostCallbacks callbacks,
                                               app::Logger& logger) {
    return std::make_unique<NativeWebView>(std::move(options), std::move(callbacks), logger);
}

void OpenHostDirectory(const Path& path) {
    Object<GFile> file(g_file_new_for_path(path.c_str()));
    std::unique_ptr<char, decltype(&g_free)> uri(g_file_get_uri(file.get()), g_free);
    if (!g_app_info_launch_default_for_uri(uri.get(), nullptr, nullptr))
        throw std::runtime_error("Cannot open directory");
}
}  // namespace ogplay::hal
