#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>

namespace ogplay::audio {

// android.media.ToneGenerator voices: the API 19 tone tables, sequencer and sine generators,
// pulled by the session mix instead of an AudioTrack callback.
class ToneGeneratorMixer final {
public:
    using ToneId = std::uint32_t;

    ToneGeneratorMixer();
    ~ToneGeneratorMixer();
    ToneGeneratorMixer(const ToneGeneratorMixer&) = delete;
    ToneGeneratorMixer& operator=(const ToneGeneratorMixer&) = delete;

    // AudioSystem::linearToLog of a 0..100 ToneGenerator volume.
    [[nodiscard]] static float VolumeGain(std::int32_t volume);

    [[nodiscard]] ToneId Create(std::int32_t audio_stream, float gain);
    void Destroy(ToneId tone) noexcept;
    // Replaces a sounding tone after its fade-out. duration_ms -1 leaves the tone unlimited.
    // Returns false for a tone type outside the table.
    [[nodiscard]] bool Start(ToneId tone, std::int32_t type, std::int32_t duration_ms, std::uint64_t now_ns);
    // The tone still sounds for at least the time between Start and Stop, then fades out.
    void Stop(ToneId tone, std::uint64_t now_ns);
    [[nodiscard]] bool Playing(ToneId tone) const;
    // Adds every tone to an interleaved stereo accumulator; stream_gains is indexed by stream type.
    void MixIntoAccumulator(std::span<std::int64_t> accumulator, std::uint32_t output_rate,
                            std::span<const float> stream_gains);

private:
    struct Voice;

    mutable std::mutex mutex_;
    std::map<ToneId, std::unique_ptr<Voice>> voices_;
    ToneId next_{1};
};

}  // namespace ogplay::audio
