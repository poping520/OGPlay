#pragma once

#include <filesystem>
#include <map>
#include "ogplay/hal/webview_host.h"

namespace ogplay::hal {

class LinuxGameIcons final : public GameIconRegistry {
public:
    LinuxGameIcons(const std::filesystem::path& root, app::Logger& logger)
        : cache_(root / "cache" / "running-icons"), logger_(logger) {}

    void Sync(std::span<const DesktopGameIcon> icons, std::span<const std::byte> branding) override;

private:
    std::filesystem::path cache_;
    app::Logger& logger_;
    std::map<std::string, std::string> published_;
    bool initialized_{};
};

}  // namespace ogplay::hal
