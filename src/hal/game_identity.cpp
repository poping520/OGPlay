#include "ogplay/hal/host_environment.h"

#include <algorithm>
#include <cctype>

namespace ogplay::hal {

// Platforms without per-style desktop entries keep a single identity per installation.
void SetGameApplicationIdentity(std::string_view installation, const std::filesystem::path&, std::string_view) {
    std::string identity = "OGPlay.Game.";
    for (const char c : installation)
        identity.push_back(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' ? c : '_');
    identity.resize(std::min<std::size_t>(identity.size(), 128));
    SetHostApplicationIdentity(identity);
}

}  // namespace ogplay::hal
