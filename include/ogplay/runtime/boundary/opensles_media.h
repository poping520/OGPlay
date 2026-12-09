#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ogplay::audio {
class EncodedAudioDataSource;
class EncodedMusicMixer;
}  // namespace ogplay::audio

namespace ogplay::runtime {

struct OpenSlesMediaHooks final {
    // Synchronous, owning FD window capture on the caller; never takes the VM lock.
    // A null result carries its failure reason in error.
    std::function<std::shared_ptr<const audio::EncodedAudioDataSource>(std::int32_t fd, std::uint64_t offset,
                                                                       std::uint64_t length, std::string& error)>
        capture_fd;
    // Outlives the boundary module. Rendering stays in the session's shared mix pass.
    audio::EncodedMusicMixer* music{};
};

}  // namespace ogplay::runtime
