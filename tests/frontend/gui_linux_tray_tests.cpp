#include <doctest/doctest.h>
#include <gtk/gtk.h>

#include <fstream>

#include "ogplay/app/host.h"
#include "ogplay/app/logging.h"
#include "ogplay/hal/webview_host.h"

namespace {
constexpr auto watcher = "org.kde.StatusNotifierWatcher";
constexpr auto path = "/StatusNotifierWatcher";
constexpr auto interface_xml = R"(<node><interface name="org.kde.StatusNotifierWatcher">
    <method name="RegisterStatusNotifierItem"><arg type="s" direction="in"/></method>
    <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
</interface></node>)";

struct Session {
    GtkApplication* app = gtk_application_new("org.ogplay.TrayTest", G_APPLICATION_NON_UNIQUE);
    GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(interface_xml, nullptr);

    ~Session() {
        g_object_unref(app);
        g_dbus_node_info_unref(info);
    }
};
}  // namespace

TEST_CASE("Linux tray restores a hidden launcher when its panel disappears" * doctest::skip()) {
    using namespace ogplay;
    // Never claim a watcher name on the user's desktop when invoking doctest directly.
    REQUIRE(g_getenv("OGPLAY_TEST_TRAY_SESSION") != nullptr);
    Session session;
    REQUIRE(g_application_register(G_APPLICATION(session.app), nullptr, nullptr));
    auto* connection = g_application_get_dbus_connection(G_APPLICATION(session.app));
    REQUIRE(connection);
    bool registered = false;
    GDBusInterfaceVTable methods{};
    methods.method_call = [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*,
                             GDBusMethodInvocation* call, gpointer data) {
        *static_cast<bool*>(data) = true;
        g_dbus_method_invocation_return_value(call, nullptr);
    };
    methods.get_property = [](GDBusConnection*, const char*, const char*, const char*, const char*, GError**,
                              gpointer) { return g_variant_new_boolean(TRUE); };
    const auto object = g_dbus_connection_register_object(connection, path, session.info->interfaces[0], &methods,
                                                          &registered, nullptr, nullptr);
    REQUIRE(object != 0);
    const auto owner = g_bus_own_name_on_connection(connection, watcher, G_BUS_NAME_OWNER_FLAGS_NONE, nullptr, nullptr,
                                                    nullptr, nullptr);
    const auto root =
        std::filesystem::temp_directory_path() / ("ogplay-tray-" + std::to_string(app::MonotonicClock::NowNs()));
    std::filesystem::create_directories(root);
    std::ofstream(root / "manifest.json") << "{}";
    std::ofstream(root / "index.html") << "<title>Tray</title>";
    app::Logger logger;
    hal::WebViewShellText text;
    text.tray_show = "Show";
    text.tray_quit = "Quit";
    int stage = 0;
    const auto deadline = app::MonotonicClock::NowNs() + 10000000000ULL;
    auto host = hal::CreateWebViewHost({root / "index.html", std::nullopt, {}, text, {}, root},
                                       {[](std::string_view) { return std::string("{}"); },
                                        [&] {
                                            if (app::MonotonicClock::NowNs() > deadline)
                                                throw std::runtime_error("Tray transition timed out");
                                            auto* list = gtk_application_get_windows(session.app);
                                            REQUIRE(list);
                                            auto* window = GTK_WINDOW(list->data);
                                            const bool visible = gtk_widget_get_visible(GTK_WIDGET(window));
                                            if (stage == 0 && registered) {
                                                CHECK(visible);
                                                ++stage;
                                                gtk_window_close(window);
                                            } else if (stage == 1 && !visible) {
                                                ++stage;
                                                g_bus_unown_name(owner);
                                            } else if (stage == 2 && visible) {
                                                ++stage;
                                                gtk_window_close(window);
                                            }
                                        }},
                                       logger);
    CHECK(host->Run() == 0);
    CHECK(stage == 3);
    if (stage < 2) g_bus_unown_name(owner);
    g_dbus_connection_unregister_object(connection, object);
    host.reset();
    std::error_code error;
    std::filesystem::remove_all(root, error);
}
