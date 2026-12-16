#pragma once

#include <glib.h>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ogplay::hal {

inline std::string GameIconDigest(std::span<const std::byte> bytes) {
    std::unique_ptr<char, decltype(&g_free)> digest(
        g_compute_checksum_for_data(G_CHECKSUM_SHA256, reinterpret_cast<const guchar*>(bytes.data()), bytes.size()),
        g_free);
    return digest.get();
}

// Used by the desktop launcher and the SDL game process. Keep filenames and app_id identical.
inline std::string GameDesktopId(const std::filesystem::path& icon, std::string_view style) {
    if (style.empty() || style.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string_view::npos)
        throw std::invalid_argument("invalid desktop icon style");
    const auto path = std::filesystem::absolute(icon).lexically_normal().generic_u8string();
    return "OGPlay.Game." + GameIconDigest(std::as_bytes(std::span(path))).substr(0, 32) + "." + std::string(style);
}

}  // namespace ogplay::hal
