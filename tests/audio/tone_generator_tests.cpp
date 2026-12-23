#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

#include "ogplay/audio/tone_generator.h"

namespace {
using ogplay::audio::ToneGeneratorMixer;

constexpr std::uint32_t kRate = 48000U;
constexpr std::array<float, 1> kUnity{1.0F};

// Left channel of `milliseconds` of audio, pulled in 10 ms device buffers.
std::vector<double> Pull(ToneGeneratorMixer& mixer, const std::uint32_t milliseconds) {
    std::vector<double> result;
    for (std::uint32_t at = 0; at < milliseconds; at += 10U) {
        std::vector<std::int64_t> block(kRate / 100U * 2U);
        mixer.MixIntoAccumulator(block, kRate, kUnity);
        for (std::size_t frame = 0; frame < block.size(); frame += 2U) {
            CHECK(block[frame] == block[frame + 1U]);
            result.push_back(static_cast<double>(block[frame]));
        }
    }
    return result;
}

double Amplitude(const std::span<const double> samples, const double frequency) {
    double real{}, imaginary{};
    for (std::size_t index = 0; index < samples.size(); ++index) {
        const auto angle = 2.0 * std::numbers::pi * frequency * static_cast<double>(index) / kRate;
        real += samples[index] * std::cos(angle);
        imaginary += samples[index] * std::sin(angle);
    }
    return 2.0 * std::hypot(real, imaginary) / static_cast<double>(samples.size());
}

bool Silent(const std::vector<double>& samples, const std::uint32_t from_ms, const std::uint32_t to_ms) {
    return std::all_of(samples.begin() + from_ms * (kRate / 1000U), samples.begin() + to_ms * (kRate / 1000U),
                       [](const double sample) { return sample == 0.0; });
}
}  // namespace

TEST_CASE("ToneGenerator renders DTMF pairs and honours the duration") {
    ToneGeneratorMixer mixer;
    const auto tone = mixer.Create(0, 1.0F);
    CHECK_FALSE(mixer.Start(tone, 99, -1, 0U));
    CHECK_FALSE(mixer.Start(tone, -1, -1, 0U));
    REQUIRE(mixer.Start(tone, 5, 300, 0U));  // 1336 Hz + 770 Hz
    const auto samples = Pull(mixer, 500);
    // A short window: the fixed-point oscillator runs slightly off its nominal frequency.
    const std::span body(samples.data(), kRate / 20U);
    // Each of two waves gets 0.9 / 3 of full scale.
    CHECK(Amplitude(body, 1336.0) == doctest::Approx(0.3 * 32767.0).epsilon(0.05));
    CHECK(Amplitude(body, 770.0) == doctest::Approx(0.3 * 32767.0).epsilon(0.05));
    CHECK(Amplitude(body, 1000.0) < 200.0);
    CHECK_FALSE(Silent(samples, 280, 300));
    CHECK(Silent(samples, 340, 500));
    CHECK_FALSE(mixer.Playing(tone));
}

TEST_CASE("ToneGenerator sequences pulses, loops and restarts") {
    ToneGeneratorMixer mixer;
    const auto tone = mixer.Create(0, 1.0F);
    REQUIRE(mixer.Start(tone, 25, -1, 0U));  // TONE_PROP_ACK: 1200 Hz, 100 ms on/off, twice
    auto samples = Pull(mixer, 600);
    CHECK_FALSE(Silent(samples, 0, 80));
    CHECK(Silent(samples, 130, 190));
    CHECK_FALSE(Silent(samples, 230, 280));
    CHECK(Silent(samples, 330, 600));
    CHECK_FALSE(mixer.Playing(tone));

    REQUIRE(mixer.Start(tone, 45, -1, 0U));  // ISDN normal alternates 2091/2556 Hz twenty times
    samples = Pull(mixer, 1500);
    CHECK(Amplitude(std::span(samples).first(kRate), 2556.0) > 3000.0);
    CHECK_FALSE(Silent(samples, 1400, 1500));

    REQUIRE(mixer.Start(tone, 16, -1, 0U));  // the dial tone replaces it after one fade-out block
    samples = Pull(mixer, 200);
    CHECK(Amplitude(std::span(samples).subspan(kRate / 10U), 425.0) > 10000.0);
    CHECK(Amplitude(std::span(samples).subspan(kRate / 10U), 2556.0) < 200.0);
}

TEST_CASE("ToneGenerator stop keeps the requested time and volume follows API 19") {
    ToneGeneratorMixer mixer;
    const auto tone = mixer.Create(0, ToneGeneratorMixer::VolumeGain(100));
    REQUIRE(mixer.Start(tone, 16, -1, 1'000'000'000U));
    mixer.Stop(tone, 1'100'000'000U);  // before the first pull
    const auto samples = Pull(mixer, 200);
    CHECK_FALSE(Silent(samples, 80, 100));
    CHECK(Silent(samples, 140, 200));
    CHECK(ToneGeneratorMixer::VolumeGain(0) == 0.0F);
    CHECK(ToneGeneratorMixer::VolumeGain(100) == 1.0F);
    CHECK(ToneGeneratorMixer::VolumeGain(60) == doctest::Approx(0.1).epsilon(0.001));  // -20 dB
}
