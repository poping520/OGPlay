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

struct OpenSlesVolume final {
    std::int16_t millibel{}, direct_level{}, stereo_position{};
    bool mute{}, stereo_enabled{};
    std::uint8_t mute_mask{}, solo_mask{};
    [[nodiscard]] StereoGain Gain(std::uint8_t channels) const;
};

void SaturateStereoPcm16(std::span<const std::int64_t> accumulator,
                         std::span<std::int16_t> output);

void CopyPcm16IntoAccumulator(std::span<const std::int16_t> pcm,
                              std::span<std::int64_t> accumulator);

}  // namespace ogplay::audio
