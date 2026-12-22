// OpenSL ES output with a software synthesizer: a sequenced soundtrack, wind and beam beds, and
// one-shot effects triggered by the game thread through a lock-free queue.
#pragma once

#include <stdint.h>

#include <atomic>
#include <string>

namespace bench {

enum Sound {
    kSoundExplosion,
    kSoundPassBy,
    kSoundSparks,
    kSoundMissile,
    kSoundCharge,
    kSoundHorn,
    kSoundLaser,
    kSoundCount
};

class Audio {
public:
    bool Start(std::string& error);
    void Stop();
    void Pause(bool paused);
    // Game thread only.
    void Trigger(Sound sound, float gain, float pitch, float pan);
    void SetBeds(float wind, float beam);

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
    std::atomic<float> wind_{0.4f}, beam_{0.0f};
    std::atomic<uint32_t> underruns_{0}, callbacks_{0};
    void* state_ = nullptr;
};

}  // namespace bench
