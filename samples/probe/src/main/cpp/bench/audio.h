// OpenSL ES output with a software synthesizer: a sequenced soundtrack, rain and city beds, and
// one-shot effects triggered by the game thread through a lock-free queue.
#pragma once

#include <stdint.h>

#include <atomic>
#include <string>

namespace bench {

enum Sound { kSoundThunder, kSoundExplosion, kSoundPassBy, kSoundSparks, kSoundCount };

class Audio {
public:
    bool Start(std::string& error);
    void Stop();
    void Pause(bool paused);
    // Game thread only.
    void Trigger(Sound sound, float gain, float pitch, float pan);
    void SetBeds(float rain, float city);

    uint32_t Underruns() const { return underruns_.load(); }

    uint32_t Callbacks() const { return callbacks_.load(); }

    // Called on the OpenSL callback thread.
    void Render(int16_t* out, int frames);
    void OnBufferDone();

private:
    struct Command {
        uint8_t sound;
        float gain, pitch, pan;
    };

    static constexpr int kQueue = 64;
    Command queue_[kQueue];
    std::atomic<uint32_t> head_{0}, tail_{0};
    std::atomic<float> rain_{0.8f}, city_{0.6f};
    std::atomic<uint32_t> underruns_{0}, callbacks_{0};
    void* state_ = nullptr;
};

}  // namespace bench
