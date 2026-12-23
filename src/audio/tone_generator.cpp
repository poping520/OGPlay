/*
 * Copyright (C) 2008 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
// Port of android-4.4.4_r2.0.1 frameworks/av/media/libmedia/ToneGenerator.cpp.

#include "ogplay/audio/tone_generator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ogplay::audio {
namespace {

constexpr std::uint32_t kInf = 0xFFFFFFFFU;
constexpr std::int32_t kSignalOff = 98;

struct Segment final {
    std::uint32_t duration_ms{};             // 0 ends the sequence
    std::array<std::uint16_t, 4> waves{};    // zero-terminated Hz list; empty is silence
    std::uint16_t loop_count{}, loop_index{};
};

struct Descriptor final {
    std::array<Segment, 13> segments{};
    std::uint32_t repeat_count{}, repeat_segment{};
};

// Indexed by ToneGenerator.TONE_*. The regional ANSI/JAPAN variants are omitted: the simulated
// device has no SIM, so gsm.operator.iso-country is empty and API 19 selects CEPT.
// clang-format off
constexpr std::array<Descriptor, 99> kTones{{
    {{{{kInf, {1336, 941}}}}, kInf, 0},  // TONE_DTMF_0
    {{{{kInf, {1209, 697}}}}, kInf, 0},  // TONE_DTMF_1
    {{{{kInf, {1336, 697}}}}, kInf, 0},  // TONE_DTMF_2
    {{{{kInf, {1477, 697}}}}, kInf, 0},  // TONE_DTMF_3
    {{{{kInf, {1209, 770}}}}, kInf, 0},  // TONE_DTMF_4
    {{{{kInf, {1336, 770}}}}, kInf, 0},  // TONE_DTMF_5
    {{{{kInf, {1477, 770}}}}, kInf, 0},  // TONE_DTMF_6
    {{{{kInf, {1209, 852}}}}, kInf, 0},  // TONE_DTMF_7
    {{{{kInf, {1336, 852}}}}, kInf, 0},  // TONE_DTMF_8
    {{{{kInf, {1477, 852}}}}, kInf, 0},  // TONE_DTMF_9
    {{{{kInf, {1209, 941}}}}, kInf, 0},  // TONE_DTMF_S
    {{{{kInf, {1477, 941}}}}, kInf, 0},  // TONE_DTMF_P
    {{{{kInf, {1633, 697}}}}, kInf, 0},  // TONE_DTMF_A
    {{{{kInf, {1633, 770}}}}, kInf, 0},  // TONE_DTMF_B
    {{{{kInf, {1633, 852}}}}, kInf, 0},  // TONE_DTMF_C
    {{{{kInf, {1633, 941}}}}, kInf, 0},  // TONE_DTMF_D
    {{{{kInf, {425}}}}, kInf, 0},  // TONE_SUP_DIAL
    {{{{500, {425}}, {500, {}}}}, kInf, 0},  // TONE_SUP_BUSY
    {{{{200, {425}}, {200, {}}}}, kInf, 0},  // TONE_SUP_CONGESTION
    {{{{200, {425}}}}, 0, 0},  // TONE_SUP_RADIO_ACK
    {{{{200, {425}}, {200, {}}}}, 2, 0},  // TONE_SUP_RADIO_NOTAVAIL
    {{{{330, {950, 1400, 1800}}, {1000, {}}}}, kInf, 0},  // TONE_SUP_ERROR
    {{{{200, {425}}, {600, {}}, {200, {425}}, {3000, {}}}}, kInf, 0},  // TONE_SUP_CALL_WAITING
    {{{{1000, {425}}, {4000, {}}}}, kInf, 0},  // TONE_SUP_RINGTONE
    {{{{40, {400, 1200}}}}, 0, 0},  // TONE_PROP_BEEP
    {{{{100, {1200}}, {100, {}}}}, 1, 0},  // TONE_PROP_ACK
    {{{{400, {300, 400, 500}}}}, 0, 0},  // TONE_PROP_NACK
    {{{{200, {400, 1200}}}}, 0, 0},  // TONE_PROP_PROMPT
    {{{{40, {400, 1200}}, {200, {}}, {40, {400, 1200}}}}, 0, 0},  // TONE_PROP_BEEP2
    {{{{250, {440}}, {250, {620}}}}, kInf, 0},  // TONE_SUP_INTERCEPT
    {{{{250, {440}}, {250, {620}}}}, 7, 0},  // TONE_SUP_INTERCEPT_ABBREV
    {{{{250, {480, 620}}, {250, {}}}}, 7, 0},  // TONE_SUP_CONGESTION_ABBREV
    {{{{100, {350, 440}}, {100, {}}}}, 2, 0},  // TONE_SUP_CONFIRM
    {{{{100, {480}}, {100, {}}}}, 3, 0},  // TONE_SUP_PIP
    {{{{kInf, {425}}}}, kInf, 0},  // TONE_CDMA_DIAL_TONE_LITE
    {{{{2000, {440, 480}}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_NETWORK_USA_RINGBACK
    {{{{250, {440}}, {250, {620}}}}, kInf, 0},  // TONE_CDMA_INTERCEPT
    {{{{250, {440}}, {250, {620}}}}, 0, 0},  // TONE_CDMA_ABBR_INTERCEPT
    {{{{250, {480, 620}}, {250, {}}}}, kInf, 0},  // TONE_CDMA_REORDER
    {{{{250, {480, 620}}, {250, {}}}}, 7, 0},  // TONE_CDMA_ABBR_REORDER
    {{{{500, {480, 620}}, {500, {}}}}, kInf, 0},  // TONE_CDMA_NETWORK_BUSY
    {{{{100, {350, 440}}, {100, {}}}}, 2, 0},  // TONE_CDMA_CONFIRM
    {{{{500, {660, 1000}}}}, 0, 0},  // TONE_CDMA_ANSWER
    {{{{300, {440}}}}, 0, 0},  // TONE_CDMA_NETWORK_CALLWAITING
    {{{{100, {480}}, {100, {}}}}, 3, 0},  // TONE_CDMA_PIP
    {{{{32, {2091}}, {64, {2556}, 19, 0}, {32, {2091}}, {48, {2556}}, {4000, {}}}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_NORMAL
    {{{{32, {2091}}, {64, {2556}, 7, 0}, {32, {2091}}, {400, {}}, {32, {2091}}, {64, {2556}, 7, 4}, {32, {2091}}, {4000, {}}}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_INTERGROUP
    {{{{32, {2091}}, {64, {2556}, 3, 0}, {16, {2091}}, {200, {}}, {32, {2091}}, {64, {2556}, 3, 4}, {16, {2091}}, {200, {}}}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_SP_PRI
    {{{}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_PAT3
    {{{{32, {2091}}, {64, {2556}, 4, 0}, {20, {2091}}}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_PING_RING
    {{{}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_PAT5
    {{{}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_PAT6
    {{{}}, 0, 0},  // TONE_CDMA_CALL_SIGNAL_ISDN_PAT7
    {{{{25, {3700}}, {25, {4000}, 39, 0}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_L
    {{{{25, {2600}}, {25, {2900}, 39, 0}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_MED_L
    {{{{25, {1300}}, {25, {1450}, 39, 0}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_L
    {{{{25, {3700}}, {25, {4000}, 15, 0}, {400, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_SS
    {{{{25, {2600}}, {25, {2900}, 15, 0}, {400, {}}}}, kInf, 0},  // TONE_CDMA_MED_SS
    {{{{25, {1300}}, {25, {1450}, 15, 0}, {400, {}}}}, kInf, 0},  // TONE_CDMA_LOW_SS
    {{{{25, {3700}}, {25, {4000}, 7, 0}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 3}, {200, {}}, {25, {3700}}, {25, {4000}, 15, 6}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_SSL
    {{{{25, {2600}}, {25, {2900}, 7, 0}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 3}, {200, {}}, {25, {2600}}, {25, {2900}, 15, 6}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_MED_SSL
    {{{{25, {1300}}, {25, {1450}, 7, 0}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 3}, {200, {}}, {25, {1300}}, {25, {1450}, 15, 6}, {4000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_SSL
    {{{{25, {3700}}, {25, {4000}, 19, 0}, {1000, {}}, {25, {3700}}, {25, {4000}, 19, 3}, {3000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_SS_2
    {{{{25, {2600}}, {25, {2900}, 19, 0}, {1000, {}}, {25, {2600}}, {25, {2900}, 19, 3}, {3000, {}}}}, kInf, 0},  // TONE_CDMA_MED_SS_2
    {{{{25, {1300}}, {25, {1450}, 19, 0}, {1000, {}}, {25, {1300}}, {25, {1450}, 19, 3}, {3000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_SS_2
    {{{{25, {3700}}, {25, {4000}, 9, 0}, {500, {}}, {25, {3700}}, {25, {4000}, 19, 3}, {500, {}}, {25, {3700}}, {25, {4000}, 9, 6}, {3000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_SLS
    {{{{25, {2600}}, {25, {2900}, 9, 0}, {500, {}}, {25, {2600}}, {25, {2900}, 19, 3}, {500, {}}, {25, {2600}}, {25, {2900}, 9, 6}, {3000, {}}}}, kInf, 0},  // TONE_CDMA_MED_SLS
    {{{{25, {1300}}, {25, {1450}, 9, 0}, {500, {}}, {25, {1300}}, {25, {1450}, 19, 3}, {500, {}}, {25, {1300}}, {25, {1450}, 9, 6}, {3000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_SLS
    {{{{25, {3700}}, {25, {4000}, 9, 0}, {500, {}}, {25, {3700}}, {25, {4000}, 9, 3}, {500, {}}, {25, {3700}}, {25, {4000}, 9, 6}, {500, {}}, {25, {3700}}, {25, {4000}, 9, 9}, {2500, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_S_X4
    {{{{25, {2600}}, {25, {2900}, 9, 0}, {500, {}}, {25, {2600}}, {25, {2900}, 9, 3}, {500, {}}, {25, {2600}}, {25, {2900}, 9, 6}, {500, {}}, {25, {2600}}, {25, {2900}, 9, 9}, {2500, {}}}}, kInf, 0},  // TONE_CDMA_MED_S_X4
    {{{{25, {1300}}, {25, {1450}, 9, 0}, {500, {}}, {25, {1300}}, {25, {1450}, 9, 3}, {500, {}}, {25, {1300}}, {25, {1450}, 9, 6}, {500, {}}, {25, {1300}}, {25, {1450}, 9, 9}, {2500, {}}}}, kInf, 0},  // TONE_CDMA_LOW_S_X4
    {{{{25, {3700}}, {25, {4000}, 19, 0}, {2000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_PBX_L
    {{{{25, {2600}}, {25, {2900}, 19, 0}, {2000, {}}}}, kInf, 0},  // TONE_CDMA_MED_PBX_L
    {{{{25, {1300}}, {25, {1450}, 19, 0}, {2000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_PBX_L
    {{{{25, {3700}}, {25, {4000}, 7, 0}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 3}, {2000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_PBX_SS
    {{{{25, {2600}}, {25, {2900}, 7, 0}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 3}, {2000, {}}}}, kInf, 0},  // TONE_CDMA_MED_PBX_SS
    {{{{25, {1300}}, {25, {1450}, 7, 0}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 3}, {2000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_PBX_SS
    {{{{25, {3700}}, {25, {4000}, 7, 0}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 3}, {200, {}}, {25, {3700}}, {25, {4000}, 15, 6}, {1000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_PBX_SSL
    {{{{25, {2600}}, {25, {2900}, 7, 0}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 3}, {200, {}}, {25, {2600}}, {25, {2900}, 15, 6}, {1000, {}}}}, kInf, 0},  // TONE_CDMA_MED_PBX_SSL
    {{{{25, {1300}}, {25, {1450}, 7, 0}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 3}, {200, {}}, {25, {1300}}, {25, {1450}, 15, 6}, {1000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_PBX_SSL
    {{{{25, {3700}}, {25, {4000}, 7, 0}, {200, {}}, {25, {3700}}, {25, {4000}, 15, 3}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 6}, {1000, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_PBX_SLS
    {{{{25, {2600}}, {25, {2900}, 7, 0}, {200, {}}, {25, {2600}}, {25, {2900}, 15, 3}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 6}, {1000, {}}}}, kInf, 0},  // TONE_CDMA_MED_PBX_SLS
    {{{{25, {1300}}, {25, {1450}, 7, 0}, {200, {}}, {25, {1300}}, {25, {1450}, 15, 3}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 6}, {1000, {}}}}, kInf, 0},  // TONE_CDMA_LOW_PBX_SLS
    {{{{25, {3700}}, {25, {4000}, 7, 0}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 3}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 6}, {200, {}}, {25, {3700}}, {25, {4000}, 7, 9}, {800, {}}}}, kInf, 0},  // TONE_CDMA_HIGH_PBX_S_X4
    {{{{25, {2600}}, {25, {2900}, 7, 0}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 3}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 6}, {200, {}}, {25, {2600}}, {25, {2900}, 7, 9}, {800, {}}}}, kInf, 0},  // TONE_CDMA_MED_PBX_S_X4
    {{{{25, {1300}}, {25, {1450}, 7, 0}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 3}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 6}, {200, {}}, {25, {1300}}, {25, {1450}, 7, 9}, {800, {}}}}, kInf, 0},  // TONE_CDMA_LOW_PBX_S_X4
    {{{{62, {1109}}, {62, {784}}, {62, {740}}, {62, {622}}, {62, {1109}}}}, 0, 0},  // TONE_CDMA_ALERT_NETWORK_LITE
    {{{{62, {1245}}, {62, {659}, 2, 0}, {62, {1245}}}}, 0, 0},  // TONE_CDMA_ALERT_AUTOREDIAL_LITE
    {{{{400, {1150, 770}}}}, 0, 0},  // TONE_CDMA_ONE_MIN_BEEP
    {{{{120, {941, 1477}}}}, 0, 0},  // TONE_CDMA_KEYPAD_VOLUME_KEY_LITE
    {{{{375, {587}}, {125, {1175}}}}, 0, 0},  // TONE_CDMA_PRESSHOLDKEY_LITE
    {{{{62, {587}}, {62, {784}}, {62, {831}}, {62, {784}}, {62, {1109}}, {62, {784}}, {62, {831}}, {62, {784}}}}, 0, 0},  // TONE_CDMA_ALERT_INCALL_LITE
    {{{{125, {941}}, {10, {}, 2, 0}, {4990, {}}}}, kInf, 0},  // TONE_CDMA_EMERGENCY_RINGBACK
    {{{{125, {1319}}, {125, {}}}}, 2, 0},  // TONE_CDMA_ALERT_CALL_GUARD
    {{{{125, {1047}}, {125, {370}}}}, 0, 0},  // TONE_CDMA_SOFT_ERROR_LITE
    {{{{125, {1480}}, {125, {1397}}, {125, {784}}}}, 0, 0},  // TONE_CDMA_CALLDROP_LITE
    {{{{500, {425}}, {500, {}}}}, 0, 0},  // TONE_CDMA_NETWORK_BUSY_ONE_SHOT
    {{{{400, {1150, 770}}}}, 0, 0},  // TONE_CDMA_ABBR_ALERT
    {{{}}, 0, 0},  // TONE_CDMA_SIGNAL_OFF
}};
// clang-format on

class WaveGenerator final {
public:
    enum class Command : std::uint8_t { start, resume, stop };

    WaveGenerator(const std::uint32_t rate, const std::uint16_t frequency, const float volume) {
        constexpr double kAmplitude = 32000.0;
        const auto angle = 2.0 * std::numbers::pi * frequency / rate;
        initial_s2_ = s2_ = static_cast<std::int16_t>(-kAmplitude * std::sin(angle));
        amplitude_ = std::min(static_cast<std::int32_t>(32767.0 * 32767.0 * volume / kAmplitude), 32500);
        coefficient_ = static_cast<std::int32_t>(std::min(32768.0 * std::cos(angle), 32767.0));
    }

    void Generate(const std::span<std::int16_t> output, const Command command) {
        auto s1 = command == Command::start ? 0 : static_cast<std::int32_t>(s1_);
        auto s2 = static_cast<std::int32_t>(command == Command::start ? initial_s2_ : s2_);
        auto amplitude = amplitude_ << 16;
        const auto step =
            command == Command::stop && !output.empty() ? amplitude / static_cast<std::int32_t>(output.size()) : 0;
        for (auto& sample : output) {
            const auto next = ((coefficient_ * s1) >> 14) - s2;
            s2 = s1;
            s1 = next;
            sample = static_cast<std::int16_t>(sample + static_cast<std::int16_t>(((amplitude >> 16) * next) >> 15));
            amplitude -= step;
        }
        s1_ = static_cast<std::int16_t>(s1);
        s2_ = static_cast<std::int16_t>(s2);
    }

private:
    std::int32_t coefficient_{}, amplitude_{};  // Q14 2cos(w), Q15 gain
    std::int16_t s1_{}, s2_{}, initial_s2_{};
};

}  // namespace

struct ToneGeneratorMixer::Voice final {
    enum class State : std::uint8_t { idle, starting, playing, stopping, stopped, restarting };
    using Command = WaveGenerator::Command;

    std::int32_t audio_stream{};
    float gain{};
    State state{State::idle};
    const Descriptor* tone{};
    const Descriptor* next_tone{};
    std::int32_t duration_ms{};
    std::uint64_t started_ns{};
    std::optional<std::uint64_t> stop_after_ns;  // Stop arrived before the tone was prepared
    bool prepared{};
    std::uint32_t rate{};
    std::uint32_t total{}, next_segment{}, maximum{};
    std::uint32_t segment{}, repeats{}, loops{};
    std::map<std::uint16_t, WaveGenerator> waves;

    // Sample counters wrap like the original 32-bit ones.
    [[nodiscard]] std::uint32_t Samples(const std::uint32_t milliseconds) const { return milliseconds * rate / 1000U; }

    [[nodiscard]] std::uint32_t ElapsedSamples(const std::uint64_t elapsed_ns) const {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(elapsed_ns / 1'000'000U * rate / 1000U, kInf - 1U));
    }

    void Prepare(const std::uint32_t output_rate) {
        rate = output_rate;
        tone = next_tone;
        waves.clear();
        for (const auto& part : tone->segments) {
            if (part.duration_ms == 0U) break;
            // The original divides by the wave count plus one.
            const auto divisor = std::ranges::find(part.waves, 0U) - part.waves.begin() + 1;
            for (const auto frequency : part.waves) {
                if (frequency == 0U) break;
                waves.try_emplace(frequency, rate, frequency, 0.9F / static_cast<float>(divisor));
            }
        }
        const auto duration = static_cast<std::uint32_t>(duration_ms);
        maximum = duration_ms == -1                                       ? kInf
                  : duration_ms > static_cast<std::int32_t>(kInf / rate) ? duration / 1000U * rate
                                                                          : Samples(duration);
        if (stop_after_ns) maximum = ElapsedSamples(*stop_after_ns);
        stop_after_ns.reset();
        total = segment = repeats = loops = 0U;
        const auto first = tone->segments[0].duration_ms;
        next_segment = first == kInf ? kInf : Samples(first);
        prepared = true;
    }

    void Play(const Segment& part, const std::span<std::int16_t> output, const Command command) {
        for (const auto frequency : part.waves) {
            if (frequency == 0U) return;
            waves.at(frequency).Generate(output, command);
        }
    }

    // One sequencer step over a block of at most 40 ms. Returns false when no sample was consumed.
    bool Step(const std::span<std::int16_t> output) {
        const auto& segments = tone->segments;
        total += static_cast<std::uint32_t>(output.size());
        auto command = Command::resume;
        if (state == State::starting) command = Command::start;
        if (state == State::stopping || state == State::restarting) {
            command = Command::stop;
            next_segment = kInf;
        }
        if (state == State::stopped) return false;
        if (segments[segment].duration_ms == 0U || total > maximum) {
            if (state == State::playing) state = State::stopping;
            if (segments[segment].duration_ms == 0U) return false;
            command = Command::stop;
            next_segment = kInf;
        }
        bool audible = segments[segment].waves[0] != 0U;
        if (total > next_segment) {
            if (audible) {
                command = Command::stop;
                Play(segments[segment], output, command);
            }
            const auto& finished = segments[segment];
            if (finished.loop_count != 0U && loops < finished.loop_count) {
                segment = finished.loop_index;
                ++loops;
            } else {
                loops = 0U;
                ++segment;
            }
            audible = true;
            if (segments[segment].duration_ms == 0U) {
                if (++repeats <= tone->repeat_count) {
                    segment = tone->repeat_segment;
                    if (segments[segment].waves[0] != 0U) command = Command::start;
                } else {
                    audible = false;
                }
            } else if (segments[segment].waves[0] != 0U) {
                command = Command::start;
            } else {
                audible = false;
            }
            next_segment += Samples(segments[segment].duration_ms);
        }
        if (audible) Play(segments[segment], output, command);
        return true;
    }

    void Render(std::span<std::int16_t> output, const std::uint32_t output_rate) {
        if (state != State::idle && (!prepared || rate != output_rate)) Prepare(output_rate);
        const auto block = static_cast<std::size_t>(rate / 50U);
        while (!output.empty() && state != State::idle) {
            const auto take = output.size() < block * 2U ? output.size() : block;
            if (Step(output.first(take))) output = output.subspan(take);
            switch (state) {
                case State::restarting:
                    Prepare(output_rate);
                    state = State::starting;
                    break;
                case State::stopping:
                    state = State::stopped;
                    return;
                case State::stopped:
                    state = State::idle;
                    waves.clear();
                    return;
                case State::starting: state = State::playing; break;
                case State::playing:
                case State::idle: break;
            }
        }
    }
};

ToneGeneratorMixer::ToneGeneratorMixer() = default;
ToneGeneratorMixer::~ToneGeneratorMixer() = default;

float ToneGeneratorMixer::VolumeGain(const std::int32_t volume) {
    constexpr float kDecibelStep = -0.5F * 2.302585093F / 20.0F;
    return volume != 0 ? std::exp(static_cast<float>(100 - volume) * kDecibelStep) : 0.0F;
}

ToneGeneratorMixer::ToneId ToneGeneratorMixer::Create(const std::int32_t audio_stream, const float gain) {
    if (audio_stream < 0 || !std::isfinite(gain)) throw std::invalid_argument("tone stream or gain is invalid");
    std::scoped_lock lock(mutex_);
    const auto id = next_++;
    auto voice = std::make_unique<Voice>();
    voice->audio_stream = audio_stream;
    voice->gain = std::clamp(gain, 0.0F, 1.0F);
    voices_.emplace(id, std::move(voice));
    return id;
}

void ToneGeneratorMixer::Destroy(const ToneId tone) noexcept {
    std::scoped_lock lock(mutex_);
    voices_.erase(tone);
}

bool ToneGeneratorMixer::Start(const ToneId tone, const std::int32_t type, const std::int32_t duration_ms,
                               const std::uint64_t now_ns) {
    if (type < 0 || static_cast<std::size_t>(type) >= kTones.size()) return false;
    if (type == kSignalOff) return true;
    std::scoped_lock lock(mutex_);
    auto& voice = *voices_.at(tone);
    using State = Voice::State;
    const bool sounding = voice.state != State::idle && voice.state != State::stopped && voice.prepared;
    voice.next_tone = &kTones[static_cast<std::size_t>(type)];
    voice.duration_ms = duration_ms;
    voice.started_ns = now_ns;
    voice.stop_after_ns.reset();
    if (!sounding) voice.prepared = false;
    voice.state = sounding ? State::restarting : State::starting;
    return true;
}

void ToneGeneratorMixer::Stop(const ToneId tone, const std::uint64_t now_ns) {
    std::scoped_lock lock(mutex_);
    auto& voice = *voices_.at(tone);
    using State = Voice::State;
    const auto elapsed = now_ns > voice.started_ns ? now_ns - voice.started_ns : 0U;
    if (voice.state == State::restarting) {
        voice.state = State::stopping;  // the pending tone never started
    } else if (voice.state == State::starting && !voice.prepared) {
        voice.stop_after_ns = elapsed;
    } else if (voice.state == State::starting || voice.state == State::playing) {
        voice.maximum = voice.ElapsedSamples(elapsed);
    }
}

bool ToneGeneratorMixer::Playing(const ToneId tone) const {
    std::scoped_lock lock(mutex_);
    return voices_.at(tone)->state != Voice::State::idle;
}

void ToneGeneratorMixer::MixIntoAccumulator(const std::span<std::int64_t> accumulator, const std::uint32_t output_rate,
                                            const std::span<const float> stream_gains) {
    if (output_rate == 0U || accumulator.size() % 2U != 0U) throw std::invalid_argument("tone mix output is invalid");
    std::scoped_lock lock(mutex_);
    std::vector<std::int16_t> mono;
    for (auto& [id, voice] : voices_) {
        if (voice->state == Voice::State::idle) continue;
        mono.assign(accumulator.size() / 2U, 0);
        voice->Render(mono, output_rate);
        const auto stream = static_cast<std::size_t>(voice->audio_stream);
        const auto gain = voice->gain * (stream < stream_gains.size() ? stream_gains[stream] : 1.0F);
        for (std::size_t frame = 0; frame < mono.size(); ++frame) {
            const auto sample = static_cast<std::int64_t>(std::lround(static_cast<float>(mono[frame]) * gain));
            accumulator[frame * 2U] += sample;
            accumulator[frame * 2U + 1U] += sample;
        }
    }
}

}  // namespace ogplay::audio
