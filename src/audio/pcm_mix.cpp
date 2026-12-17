#include "ogplay/audio/pcm_mix.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace ogplay::audio {

StereoGain OpenSlesVolume::Gain(std::uint8_t channels) const {
    if (mute) return {};
    const auto gain = std::pow(10.0, (millibel + direct_level) / 2000.0);
    StereoGain result{gain, gain};
    if (stereo_enabled) {
        if (channels == 1) {
            const auto theta = (1000 + stereo_position) * std::numbers::pi / 4000.0;
            result = {gain * std::cos(theta), gain * std::sin(theta)};
        } else if (stereo_position > 0) {
            result.left *= (1000 - stereo_position) / 1000.0;
        } else {
            result.right *= (1000 + stereo_position) / 1000.0;
        }
    }
    if ((mute_mask & 1U) || (solo_mask && !(solo_mask & 1U))) result.left = 0;
    if ((mute_mask & 2U) || (solo_mask && !(solo_mask & 2U))) result.right = 0;
    return result;
}

void SaturateStereoPcm16(const std::span<const std::int64_t> accumulator,
                         const std::span<std::int16_t> output) {
    if (accumulator.size() != output.size() || output.size() % 2U != 0U) {
        throw std::invalid_argument(
            "PCM mix saturate requires matching stereo buffers");
    }
    constexpr auto kMin = static_cast<std::int64_t>(std::numeric_limits<std::int16_t>::min());
    constexpr auto kMax = static_cast<std::int64_t>(std::numeric_limits<std::int16_t>::max());
    for (std::size_t index = 0; index < output.size(); ++index) {
        output[index] = static_cast<std::int16_t>(
            std::clamp(accumulator[index], kMin, kMax));
    }
}

void CopyPcm16IntoAccumulator(const std::span<const std::int16_t> pcm,
                              const std::span<std::int64_t> accumulator) {
    if (pcm.size() != accumulator.size()) {
        throw std::invalid_argument(
            "PCM mix copy requires matching buffer lengths");
    }
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        accumulator[index] += pcm[index];
    }
}

}  // namespace ogplay::audio
