#include "audio.h"

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <math.h>
#include <string.h>

#include <new>

namespace bench {

namespace {

constexpr int kRate = 44100;
constexpr int kFrames = 1024;
constexpr int kBuffers = 3;
constexpr int kVoices = 16;
constexpr float kTau = 6.28318530718f;

struct Voice {
    int sound = -1;
    float age = 0, gain = 0, pitch = 1, pan = 0, phase = 0, low = 0, low2 = 0;
};

struct Comb {
    float buffer[1800];
    int size, at;
    float feedback, damp, store;

    float Process(float in) {
        float out = buffer[at];
        store = out * (1 - damp) + store * damp;
        buffer[at] = in + store * feedback;
        if (++at >= size) at = 0;
        return out;
    }
};

struct Allpass {
    float buffer[600];
    int size, at;

    float Process(float in) {
        float delayed = buffer[at];
        float out = -in + delayed;
        buffer[at] = in + delayed * 0.5f;
        if (++at >= size) at = 0;
        return out;
    }
};

struct State {
    SLObjectItf engine_object = nullptr, mix_object = nullptr, player_object = nullptr;
    SLPlayItf play = nullptr;
    SLAndroidSimpleBufferQueueItf queue = nullptr;
    int16_t buffers[kBuffers][kFrames * 2];
    int next = 0;
    // Synth state, touched only by the callback thread.
    uint32_t noise = 0x1234567u;
    double sample = 0;
    float bass_phase = 0, bass_low = 0, arp_phase = 0, pad_phase[6] = {}, pad_low = 0;
    float kick_phase = 0, hat_hp = 0, rain_l = 0, rain_r = 0, rain_hp = 0, hum_phase = 0, hum_low = 0;
    Voice voices[kVoices];
    Comb combs[4];
    Allpass allpasses[2];

    float Noise() {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        return (float)(int32_t)noise * (1.0f / 2147483648.0f);
    }
};

float Note(int semitone) {
    return 220.0f * powf(2.0f, (float)semitone / 12.0f);
}

float Saw(float phase) {
    return 2.0f * (phase - floorf(phase)) - 1.0f;
}

void Callback(SLAndroidSimpleBufferQueueItf, void* context) {
    static_cast<Audio*>(context)->OnBufferDone();
}

}  // namespace

bool Audio::Start(std::string& error) {
    State* s = new (std::nothrow) State();
    if (!s) {
        error = "audio: out of memory";
        return false;
    }
    state_ = s;
    static const int kCombSizes[4] = {1557, 1617, 1491, 1422};
    for (int i = 0; i < 4; ++i)
        s->combs[i] = Comb{{}, kCombSizes[i], 0, 0.8f, 0.25f, 0};
    s->allpasses[0] = Allpass{{}, 556, 0};
    s->allpasses[1] = Allpass{{}, 441, 0};

    SLresult r = slCreateEngine(&s->engine_object, 0, nullptr, 0, nullptr, nullptr);
    if (r == SL_RESULT_SUCCESS) r = (*s->engine_object)->Realize(s->engine_object, SL_BOOLEAN_FALSE);
    SLEngineItf engine = nullptr;
    if (r == SL_RESULT_SUCCESS) r = (*s->engine_object)->GetInterface(s->engine_object, SL_IID_ENGINE, &engine);
    if (r == SL_RESULT_SUCCESS) r = (*engine)->CreateOutputMix(engine, &s->mix_object, 0, nullptr, nullptr);
    if (r == SL_RESULT_SUCCESS) r = (*s->mix_object)->Realize(s->mix_object, SL_BOOLEAN_FALSE);
    SLDataLocator_AndroidSimpleBufferQueue locator = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, kBuffers};
    SLDataFormat_PCM format = {SL_DATAFORMAT_PCM,           2,
                               SL_SAMPLINGRATE_44_1,        SL_PCMSAMPLEFORMAT_FIXED_16,
                               SL_PCMSAMPLEFORMAT_FIXED_16, SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT,
                               SL_BYTEORDER_LITTLEENDIAN};
    SLDataSource source = {&locator, &format};
    SLDataLocator_OutputMix mix = {SL_DATALOCATOR_OUTPUTMIX, s->mix_object};
    SLDataSink sink = {&mix, nullptr};
    const SLInterfaceID ids[1] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE};
    const SLboolean required[1] = {SL_BOOLEAN_TRUE};
    if (r == SL_RESULT_SUCCESS)
        r = (*engine)->CreateAudioPlayer(engine, &s->player_object, &source, &sink, 1, ids, required);
    if (r == SL_RESULT_SUCCESS) r = (*s->player_object)->Realize(s->player_object, SL_BOOLEAN_FALSE);
    if (r == SL_RESULT_SUCCESS) r = (*s->player_object)->GetInterface(s->player_object, SL_IID_PLAY, &s->play);
    if (r == SL_RESULT_SUCCESS)
        r = (*s->player_object)->GetInterface(s->player_object, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &s->queue);
    if (r == SL_RESULT_SUCCESS) r = (*s->queue)->RegisterCallback(s->queue, Callback, this);
    if (r != SL_RESULT_SUCCESS) {
        error = "audio: OpenSL ES setup failed";
        Stop();
        return false;
    }
    for (int i = 0; i < kBuffers; ++i) {
        Render(s->buffers[i], kFrames);
        (*s->queue)->Enqueue(s->queue, s->buffers[i], sizeof(s->buffers[i]));
    }
    (*s->play)->SetPlayState(s->play, SL_PLAYSTATE_PLAYING);
    return true;
}

void Audio::Stop() {
    State* s = static_cast<State*>(state_);
    if (!s) return;
    if (s->player_object) (*s->player_object)->Destroy(s->player_object);
    if (s->mix_object) (*s->mix_object)->Destroy(s->mix_object);
    if (s->engine_object) (*s->engine_object)->Destroy(s->engine_object);
    delete s;
    state_ = nullptr;
}

void Audio::Pause(bool paused) {
    State* s = static_cast<State*>(state_);
    if (s && s->play) (*s->play)->SetPlayState(s->play, paused ? SL_PLAYSTATE_PAUSED : SL_PLAYSTATE_PLAYING);
}

void Audio::Trigger(Sound sound, float gain, float pitch, float pan) {
    uint32_t head = head_.load(std::memory_order_relaxed);
    if (head - tail_.load(std::memory_order_acquire) >= kQueue) return;
    queue_[head % kQueue] = {(uint8_t)sound, gain, pitch, pan};
    head_.store(head + 1, std::memory_order_release);
}

void Audio::SetBeds(float rain, float city) {
    rain_.store(rain, std::memory_order_relaxed);
    city_.store(city, std::memory_order_relaxed);
}

void Audio::OnBufferDone() {
    State* s = static_cast<State*>(state_);
    callbacks_.fetch_add(1);
    int16_t* buffer = s->buffers[s->next];
    s->next = (s->next + 1) % kBuffers;
    Render(buffer, kFrames);
    if ((*s->queue)->Enqueue(s->queue, buffer, sizeof(s->buffers[0])) != SL_RESULT_SUCCESS) underruns_.fetch_add(1);
}

void Audio::Render(int16_t* out, int frames) {
    State* s = static_cast<State*>(state_);
    // New one-shots from the game thread.
    for (uint32_t tail = tail_.load(std::memory_order_relaxed); tail != head_.load(std::memory_order_acquire); ++tail) {
        const Command& c = queue_[tail % kQueue];
        Voice* slot = &s->voices[0];
        for (Voice& v : s->voices)
            if (v.sound < 0 || v.age > slot->age) slot = &v;
        for (Voice& v : s->voices)
            if (v.sound < 0) {
                slot = &v;
                break;
            }
        *slot = Voice();
        slot->sound = c.sound, slot->gain = c.gain, slot->pitch = c.pitch, slot->pan = c.pan;
        tail_.store(tail + 1, std::memory_order_release);
    }
    float rain = rain_.load(std::memory_order_relaxed), city = city_.load(std::memory_order_relaxed);
    static const int kChords[4][3] = {{0, 3, 7}, {-4, 0, 3}, {3, 7, 10}, {-2, 2, 5}};  // Am F C G
    const double step_seconds = 60.0 / 96.0 / 4.0;
    for (int i = 0; i < frames; ++i) {
        double t = s->sample / kRate;
        s->sample += 1.0;
        int step = (int)(t / step_seconds);
        float step_t = (float)(t - step * step_seconds);
        const int* chord = kChords[(step / 16) % 4];
        // Bass on eighths, filtered saw.
        float bass_freq = Note(chord[0] - 24 + ((step / 2) % 4 == 3 ? 12 : 0));
        s->bass_phase += bass_freq / kRate;
        float bass_env = expf(-step_t * (step % 2 ? 9.0f : 5.0f));
        float bass_raw = Saw(s->bass_phase) * bass_env;
        s->bass_low += (bass_raw - s->bass_low) * (0.04f + 0.12f * bass_env);
        // Pad: two detuned saws per chord tone, slowly filtered.
        float pad = 0;
        for (int k = 0; k < 3; ++k) {
            float f = Note(chord[k] - 12);
            s->pad_phase[k * 2] += f * 1.003f / kRate;
            s->pad_phase[k * 2 + 1] += f * 0.997f / kRate;
            pad += Saw(s->pad_phase[k * 2]) + Saw(s->pad_phase[k * 2 + 1]);
        }
        s->pad_low += (pad * 0.12f - s->pad_low) * 0.02f;
        // Arpeggio on sixteenths.
        float arp_freq = Note(chord[step % 3] + 12 * ((step / 3) % 2));
        s->arp_phase += arp_freq / kRate;
        float arp = ((s->arp_phase - floorf(s->arp_phase)) < 0.5f ? 1.0f : -1.0f) * expf(-step_t * 14.0f) * 0.12f;
        // Kick on beats, hats on off-beats.
        float kick = 0;
        if (step % 4 == 0) {
            s->kick_phase += (45.0f + 120.0f * expf(-step_t * 30.0f)) / kRate;
            kick = sinf(s->kick_phase * kTau) * expf(-step_t * 9.0f) * 0.55f;
        }
        float n = s->Noise();
        s->hat_hp = n - s->hat_hp * 0.5f;
        float hat = (step % 2 == 1) ? s->hat_hp * expf(-step_t * 60.0f) * 0.06f : 0.0f;
        float music = (s->bass_low * 0.35f + s->pad_low * 0.5f + arp + kick + hat) * 0.8f;

        // Rain and the low city hum.
        float nl = s->Noise(), nr = s->Noise();
        s->rain_l += (nl - s->rain_l) * 0.35f;
        s->rain_r += (nr - s->rain_r) * 0.35f;
        s->hum_phase += 55.0f / kRate;
        s->hum_low += (s->Noise() - s->hum_low) * 0.005f;
        float hum = (sinf(s->hum_phase * kTau) * 0.05f + s->hum_low * 0.6f) * city;
        float left = music + s->rain_l * 0.09f * rain + hum, right = music + s->rain_r * 0.09f * rain + hum;

        // One-shots.
        float send = 0;
        for (Voice& v : s->voices) {
            if (v.sound < 0) continue;
            float a = v.age, x = 0;
            switch (v.sound) {
            case kSoundThunder: {
                v.low += (s->Noise() - v.low) * 0.02f;
                v.low2 += (v.low - v.low2) * 0.05f;
                x = v.low2 * 6.0f * expf(-a * 0.8f) * (1.0f + 0.5f * sinf(a * 3.0f));
                if (a > 6.0f) v.sound = -1;
                break;
            }
            case kSoundExplosion: {
                v.low += (s->Noise() - v.low) * 0.08f;
                v.phase += (40.0f + 60.0f * expf(-a * 6.0f)) / kRate;
                x = (v.low * 2.5f * expf(-a * 1.6f) + sinf(v.phase * kTau) * expf(-a * 3.5f)) * 0.9f;
                if (a > 4.0f) v.sound = -1;
                break;
            }
            case kSoundPassBy: {
                float env = expf(-(a - 0.35f) * (a - 0.35f) * 18.0f);
                float cutoff = 0.05f + 0.25f * env * v.pitch;
                v.low += (s->Noise() - v.low) * cutoff;
                v.phase += (90.0f * v.pitch * (a < 0.35f ? 1.15f : 0.87f)) / kRate;
                x = (v.low * 0.5f + Saw(v.phase) * 0.15f) * env;
                v.pan = v.pan * 0.9999f - 0.00005f;
                if (a > 1.2f) v.sound = -1;
                break;
            }
            default: {
                float crackle = (s->Noise() > 0.995f) ? s->Noise() : 0.0f;
                x = crackle * expf(-a * 2.0f) * 1.5f;
                if (a > 2.0f) v.sound = -1;
                break;
            }
            }
            x *= v.gain;
            left += x * (1.0f - v.pan) * 0.5f;
            right += x * (1.0f + v.pan) * 0.5f;
            send += x;
            v.age += 1.0f / kRate;
        }
        // Small Schroeder reverb on the one-shots and part of the music.
        float in = send * 0.3f + music * 0.15f;
        float wet = 0;
        for (Comb& c : s->combs)
            wet += c.Process(in);
        for (Allpass& ap : s->allpasses)
            wet = ap.Process(wet);
        left += wet * 0.25f;
        right += wet * 0.25f;
        // Soft clip.
        left = left / (1.0f + fabsf(left));
        right = right / (1.0f + fabsf(right));
        out[i * 2] = (int16_t)(left * 30000.0f);
        out[i * 2 + 1] = (int16_t)(right * 30000.0f);
    }
}

}  // namespace bench
