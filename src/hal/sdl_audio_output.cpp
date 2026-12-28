#include "ogplay/hal/audio.h"

#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <SDL3/SDL.h>

namespace ogplay::hal {

namespace {

[[nodiscard]] std::string RequestedDriverName(const AudioBackend backend) {
    switch (backend) {
    case AudioBackend::automatic: return {};
    case AudioBackend::dummy: return "dummy";
    }
    throw std::invalid_argument("unknown audio backend");
}

[[nodiscard]] SDL_AudioFormat SdlFormat(const AudioSampleFormat format) {
    switch (format) {
    case AudioSampleFormat::signed_16_le: return SDL_AUDIO_S16LE;
    case AudioSampleFormat::float_32_le: return SDL_AUDIO_F32LE;
    }
    throw std::invalid_argument("unknown audio sample format");
}

[[nodiscard]] std::size_t BytesPerSample(const AudioSampleFormat format) {
    switch (format) {
    case AudioSampleFormat::signed_16_le: return sizeof(std::int16_t);
    case AudioSampleFormat::float_32_le: return sizeof(float);
    }
    throw std::invalid_argument("unknown audio sample format");
}

[[nodiscard]] std::runtime_error SdlError(
    const std::string_view operation) {
    return std::runtime_error(
        std::string(operation) + " failed: " + SDL_GetError());
}

class SdlAudioOutput final : public AudioOutput {
public:
    SdlAudioOutput(AudioStreamConfig config, const AudioBackend backend)
        : config_(config),
          frame_bytes_(BytesPerSample(config.format) * config.channels) {
        if (config.sample_rate == 0U || config.channels == 0U ||
            config.channels > 8U ||
            config.sample_rate >
                static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
            throw std::invalid_argument("audio stream config is out of range");
        }
        const auto requested = RequestedDriverName(backend);
        const auto already_initialized =
            (SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) != 0U;
        if (already_initialized && !requested.empty()) {
            const auto* current = SDL_GetCurrentAudioDriver();
            if (current == nullptr || requested != current) {
                throw std::logic_error(
                    "SDL audio subsystem already uses another backend");
            }
        }
        if (!already_initialized && !requested.empty() &&
            !SDL_SetHint(SDL_HINT_AUDIO_DRIVER, requested.c_str())) {
            throw SdlError("SDL_SetHint(SDL_HINT_AUDIO_DRIVER)");
        }
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            throw SdlError("SDL_InitSubSystem(SDL_INIT_AUDIO)");
        }
        spec_ = {SdlFormat(config.format), static_cast<int>(config.channels), static_cast<int>(config.sample_rate)};
        try {
            stream_ = SDL_CreateAudioStream(&spec_, &spec_);
            if (!stream_) throw SdlError("SDL_CreateAudioStream");
            OpenPaused();
        } catch (...) {
            if (stream_) SDL_DestroyAudioStream(stream_);
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            throw;
        }
    }

    ~SdlAudioOutput() override {
        Stop();
        SDL_DestroyAudioStream(stream_);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

    [[nodiscard]] AudioStreamConfig Config() const override {
        return config_;
    }
    [[nodiscard]] bool IsStarted() const override { return started_; }
    [[nodiscard]] std::uint64_t QueuedFrames() const override {
        const auto bytes = SDL_GetAudioStreamQueued(stream_);
        if (bytes < 0) throw SdlError("SDL_GetAudioStreamQueued");
        return static_cast<std::uint64_t>(bytes) / frame_bytes_;
    }
    void Start() override {
        if (started_) return;
        if (!device_) OpenPaused();
        if (!SDL_ResumeAudioDevice(device_)) {
            const auto error = SdlError("SDL_ResumeAudioDevice");
            Stop();
            throw error;
        }
        started_ = true;
    }
    void Stop() override {
        if (device_) SDL_CloseAudioDevice(std::exchange(device_, 0));
        started_ = false;
    }
    void Submit(const std::span<const std::byte> interleaved_samples) override {
        if (interleaved_samples.size() % frame_bytes_ != 0U ||
            interleaved_samples.size() >
                static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            throw std::invalid_argument(
                "audio submission is not a complete bounded frame set");
        }
        if (interleaved_samples.empty()) return;
        if (!SDL_PutAudioStreamData(
                stream_, interleaved_samples.data(),
                static_cast<int>(interleaved_samples.size()))) {
            throw SdlError("SDL_PutAudioStreamData");
        }
    }

private:
    void OpenPaused() {
        const auto device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec_);
        if (!device) throw SdlError("SDL_OpenAudioDevice");
        // A new logical device is running. Pause before binding queued PCM.
        const bool paused = SDL_PauseAudioDevice(device);
        if (!paused || !SDL_BindAudioStream(device, stream_)) {
            const auto error = SdlError(paused ? "SDL_BindAudioStream" : "SDL_PauseAudioDevice");
            SDL_CloseAudioDevice(device);
            throw error;
        }
        device_ = device;
    }

    AudioStreamConfig config_;
    std::size_t frame_bytes_{};
    SDL_AudioStream* stream_{};
    SDL_AudioSpec spec_{};
    SDL_AudioDeviceID device_{};
    bool started_{};
};

}  // namespace

std::unique_ptr<AudioOutput> CreateSdlAudioOutput(
    const AudioStreamConfig config, const AudioBackend backend) {
    return std::make_unique<SdlAudioOutput>(config, backend);
}

}  // namespace ogplay::hal
