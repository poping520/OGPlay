#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ogplay::audio {

struct StereoGain final {
    double left;
    double right;
};

[[nodiscard]] StereoGain OpenSlesVolumeGain(std::int16_t millibel, bool mute, std::int16_t pan);

void SaturateStereoPcm16(std::span<const std::int64_t> accumulator,
                         std::span<std::int16_t> output);

void CopyPcm16IntoAccumulator(std::span<const std::int16_t> pcm,
                              std::span<std::int64_t> accumulator);

}  // namespace ogplay::audio
