#include <dlfcn.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <string_view>

using Entry = int (*)(int, const char* const[]) noexcept;

namespace {
struct Launcher {
    Entry entry;
    int argc;
    char** argv;
    int result{};
    bool running{};
};

void Activate(GApplication* app, gpointer data) {
    auto& launcher = *static_cast<Launcher*>(data);
    if (launcher.running) {
        if (auto* windows = gtk_application_get_windows(GTK_APPLICATION(app))) {
            auto* window = GTK_WINDOW(windows->data);
            gtk_widget_show(GTK_WIDGET(window));
            gtk_window_deiconify(window);
            gtk_window_present(window);
        }
        return;
    }
    launcher.running = true;
    launcher.result = launcher.entry(launcher.argc, launcher.argv);
    g_application_quit(app);
}
}  // namespace

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    const bool gui = mode != "--run-game" && mode != "--version" && mode != "--help";
    // libogplay depends on unversioned ANGLE. WebKitGTK's GStreamer stack needs
    // the system EGL symbols first, but the game must only see ANGLE first.
    if (gui && !dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL)) {
        g_warning("Cannot load system EGL: %s", dlerror());
        return 1;
    }
    auto* module = dlopen("libogplay_desktop.so", RTLD_NOW | RTLD_LOCAL);
    const auto entry = module ? reinterpret_cast<Entry>(dlsym(module, "OgplayMain")) : nullptr;
    if (!entry) {
        g_warning("Cannot load OGPlay desktop entry: %s", dlerror());
        return 1;
    }
    if (!gui || std::find(argv + 1, argv + argc, std::string_view("--smoke-frames")) != argv + argc)
        return entry(argc, argv);
    // A user bus can span multiple logins. Scope activation to the login session.
    std::string session;
    std::ifstream("/proc/self/sessionid") >> session;
    if (session.empty() || session == "4294967295") {
        if (const char* id = g_getenv("XDG_SESSION_ID")) session = id;
    }
    const auto id = "org.ogplay.Launcher.s" + std::to_string(g_str_hash(session.c_str()));
    auto* app = gtk_application_new(id.c_str(), G_APPLICATION_DEFAULT_FLAGS);
    Launcher launcher{entry, argc, argv};
    g_signal_connect(app, "activate", G_CALLBACK(Activate), &launcher);
    const int status = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return status ? status : launcher.result;
}
