#pragma once

#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <functional>
#include <memory>
#include <string>

namespace ogplay::audio {
class EncodedAudioDataSource;
class EncodedMusicMixer;
}  // namespace ogplay::audio

namespace ogplay::runtime {

struct OpenSlesPcmDevice final {
    std::uint32_t output_buffer_frames{};
    std::uint32_t output_sample_rate{};

    [[nodiscard]] std::size_t PrefetchFrames(std::uint32_t source_rate) const {
        if (output_buffer_frames == 0U || output_sample_rate == 0U || source_rate == 0U)
            throw std::invalid_argument("OpenSL PCM device configuration missing");
        // API19 AudioTrack::getMinFrameCount with minBufCount = 2.
        const auto doubled = static_cast<std::uint64_t>(output_buffer_frames) * 2U;
        if (doubled > UINT64_MAX / source_rate) throw std::invalid_argument("OpenSL PCM prefetch depth overflows");
        const auto frames = doubled * source_rate / output_sample_rate;
        if (frames == 0U || frames > SIZE_MAX) throw std::invalid_argument("OpenSL PCM prefetch depth out of range");
        return static_cast<std::size_t>(frames);
    }
};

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
