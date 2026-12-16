#include "game_icons.h"
#include "game_identity.h"

#include <glib.h>
#include <memory>
#include <stdexcept>
#include "ogplay/app/logging.h"

namespace ogplay::hal {
namespace {
using KeyFile = std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)>;

bool Owned(const std::filesystem::path& path, std::string* signature = nullptr) {
    KeyFile file(g_key_file_new(), g_key_file_unref);
    if (!g_key_file_load_from_file(file.get(), path.c_str(), G_KEY_FILE_NONE, nullptr) ||
        !g_key_file_get_boolean(file.get(), "Desktop Entry", "X-OGPlay-Running", nullptr))
        return false;
    if (signature) {
        std::unique_ptr<char, decltype(&g_free)> value(
            g_key_file_get_string(file.get(), "Desktop Entry", "X-OGPlay-Source", nullptr), g_free);
        if (value) *signature = value.get();
    }
    return true;
}

void Publish(const std::filesystem::path& entry, const std::filesystem::path& icon, const std::string& id,
             const std::string& name, const std::string& signature, const std::vector<std::byte>& png) {
    if (png.empty() || !g_file_set_contents(icon.c_str(), reinterpret_cast<const char*>(png.data()),
                                            static_cast<gssize>(png.size()), nullptr))
        throw std::runtime_error("cannot write running game icon");
    KeyFile file(g_key_file_new(), g_key_file_unref);
    g_key_file_set_boolean(file.get(), "Desktop Entry", "X-OGPlay-Running", true);
    g_key_file_set_string(file.get(), "Desktop Entry", "X-OGPlay-Source", signature.c_str());
    g_key_file_set_string(file.get(), "Desktop Entry", "Type", "Application");
    g_key_file_set_string(file.get(), "Desktop Entry", "Name", name.c_str());
    g_key_file_set_boolean(file.get(), "Desktop Entry", "NoDisplay", true);
    g_key_file_set_string(file.get(), "Desktop Entry", "Icon", icon.c_str());
    g_key_file_set_string(file.get(), "Desktop Entry", "StartupWMClass", id.c_str());
    if (!g_key_file_save_to_file(file.get(), entry.c_str(), nullptr))
        throw std::runtime_error("cannot write running game desktop entry");
}
}  // namespace

// GNOME caches desktop entries before matching a window. Publish both styles at
// library load so changing the setting does not race the next game launch.
void LinuxGameIcons::Sync(std::span<const DesktopGameIcon> icons, std::span<const std::byte> branding) {
    const auto apps = std::filesystem::path(g_get_user_data_dir()) / "applications";
    const auto brand_digest = GameIconDigest(branding);
    std::map<std::string, std::string> wanted;
    if (!initialized_) {
        std::filesystem::create_directories(apps);
        std::filesystem::create_directories(cache_);
    }
    for (const auto& item : icons) {
        const auto id = GameDesktopId(item.source, item.style);
        const auto signature = item.name + GameIconDigest(item.source_png) + brand_digest;
        wanted.emplace(id, signature);
        if (const auto it = published_.find(id); it != published_.end() && it->second == signature) continue;
        try {
            const auto desktop = apps / (id + ".desktop");
            const auto icon = cache_ / (id + ".png");
            if (std::filesystem::exists(desktop)) {
                std::string previous;
                if (!Owned(desktop, &previous)) throw std::runtime_error("desktop entry already exists");
                if (previous == signature && std::filesystem::is_regular_file(icon)) continue;
            }
            Publish(desktop, icon, id, item.name, signature, item.compose());
        } catch (const std::exception& error) {
            logger_.Write(app::LogLevel::warn, "hal.desktop.icon", error.what(), {}, {{"id", id}});
        }
    }
    if (initialized_ && wanted == published_) return;
    for (const auto& file : std::filesystem::directory_iterator(cache_)) {
        const auto id = file.path().stem().string();
        if (!id.starts_with("OGPlay.Game.") || file.path().extension() != ".png" || wanted.contains(id)) continue;
        const auto desktop = apps / (id + ".desktop");
        if (Owned(desktop)) std::filesystem::remove(desktop);
        std::filesystem::remove(file.path());
    }
    published_ = std::move(wanted);
    initialized_ = true;
}
}  // namespace ogplay::hal
