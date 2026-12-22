#include "audio.h"

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <math.h>
#include <string.h>

#include <new>

namespace bench {

namespace {

constexpr int kRate = 22050;
constexpr int kFrames = 512;
constexpr int kBuffers = 3;
constexpr int kVoices = 16;
constexpr float kTau = 6.28318530718f;

struct Voice {
    int sound = -1;
    float age = 0, gain = 0, pitch = 1, pan = 0, phase = 0, low = 0, low2 = 0;
};

struct Comb {
    float buffer[810];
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
    float buffer[280];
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
    float kick_phase = 0, hat_hp = 0, wind_l = 0, wind_r = 0, beam_phase = 0, beam_low = 0;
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

// Lookup tables, as mixers of the time used instead of libm calls for every sample.
struct Tables {
    float decay[1025], sine[1025], note[64];

    Tables() {
        for (int i = 0; i <= 1024; ++i)
            decay[i] = expf(-i * (1.0f / 128)), sine[i] = sinf(i * (kTau / 1024));
        for (int i = 0; i < 64; ++i)
            note[i] = 220.0f * powf(2.0f, (float)(i - 36) / 12.0f);
    }
};

const Tables& Table() {
    static const Tables tables;
    return tables;
}

// e^-x for x >= 0.
float Decay(const Tables& t, float x) {
    x *= 128;
    if (x >= 1024) return 0;
    int i = (int)x;
    return t.decay[i] + (t.decay[i + 1] - t.decay[i]) * (x - (float)i);
}

float Fraction(float phase) {
    return phase - (float)(int)phase;
}

// Sine of a non-negative phase in turns.
float Sine(const Tables& t, float phase) {
    float x = Fraction(phase) * 1024;
    int i = (int)x;
    return t.sine[i] + (t.sine[i + 1] - t.sine[i]) * (x - (float)i);
}

void Advance(float& phase, float turns) {
    phase = Fraction(phase + turns);
}

float Saw(float phase) {
    return 2.0f * Fraction(phase) - 1.0f;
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
    static const int kCombSizes[4] = {778, 808, 745, 711};
    for (int i = 0; i < 4; ++i)
        s->combs[i] = Comb{{}, kCombSizes[i], 0, 0.8f, 0.25f, 0};
    s->allpasses[0] = Allpass{{}, 278, 0};
    s->allpasses[1] = Allpass{{}, 220, 0};

    SLresult r = slCreateEngine(&s->engine_object, 0, nullptr, 0, nullptr, nullptr);
    if (r == SL_RESULT_SUCCESS) r = (*s->engine_object)->Realize(s->engine_object, SL_BOOLEAN_FALSE);
    SLEngineItf engine = nullptr;
    if (r == SL_RESULT_SUCCESS) r = (*s->engine_object)->GetInterface(s->engine_object, SL_IID_ENGINE, &engine);
    if (r == SL_RESULT_SUCCESS) r = (*engine)->CreateOutputMix(engine, &s->mix_object, 0, nullptr, nullptr);
    if (r == SL_RESULT_SUCCESS) r = (*s->mix_object)->Realize(s->mix_object, SL_BOOLEAN_FALSE);
    SLDataLocator_AndroidSimpleBufferQueue locator = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, kBuffers};
    SLDataFormat_PCM format = {SL_DATAFORMAT_PCM,           2,
                               SL_SAMPLINGRATE_22_05,       SL_PCMSAMPLEFORMAT_FIXED_16,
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

void Audio::SetBeds(float wind, float beam) {
    wind_.store(wind, std::memory_order_relaxed);
    beam_.store(beam, std::memory_order_relaxed);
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
    const Tables& table = Table();
    float wind = wind_.load(std::memory_order_relaxed), beam = beam_.load(std::memory_order_relaxed);
    static const int kChords[4][3] = {{0, 3, 7}, {-4, 0, 3}, {-7, -4, 0}, {-2, 2, 5}};  // Am F Dm G
    const double step_seconds = 60.0 / 96.0 / 4.0;
    for (int i = 0; i < frames; ++i) {
        double t = s->sample / kRate;
        s->sample += 1.0;
        int step = (int)(t / step_seconds);
        float step_t = (float)(t - step * step_seconds);
        const int* chord = kChords[(step / 16) % 4];
        // Bass on eighths, filtered saw.
        float bass_freq = table.note[36 + chord[0] - 24 + ((step / 2) % 4 == 3 ? 12 : 0)];
        Advance(s->bass_phase, bass_freq / kRate);
        float bass_env = Decay(table, step_t * (step % 2 ? 9.0f : 5.0f));
        float bass_raw = Saw(s->bass_phase) * bass_env;
        s->bass_low += (bass_raw - s->bass_low) * (0.08f + 0.22f * bass_env);
        // Pad: two detuned saws per chord tone, slowly filtered.
        float pad = 0;
        for (int k = 0; k < 3; ++k) {
            float f = table.note[36 + chord[k] - 12];
            Advance(s->pad_phase[k * 2], f * 1.003f / kRate);
            Advance(s->pad_phase[k * 2 + 1], f * 0.997f / kRate);
            pad += Saw(s->pad_phase[k * 2]) + Saw(s->pad_phase[k * 2 + 1]);
        }
        s->pad_low += (pad * 0.12f - s->pad_low) * 0.04f;
        // Arpeggio on sixteenths.
        float arp_freq = table.note[36 + chord[step % 3] + 12 * ((step / 3) % 2)];
        Advance(s->arp_phase, arp_freq / kRate);
        float arp = (s->arp_phase < 0.5f ? 1.0f : -1.0f) * Decay(table, step_t * 14.0f) * 0.12f;
        // Kick on beats, hats on off-beats.
        float kick = 0;
        if (step % 4 == 0) {
            Advance(s->kick_phase, (45.0f + 120.0f * Decay(table, step_t * 30.0f)) / kRate);
            kick = Sine(table, s->kick_phase) * Decay(table, step_t * 9.0f) * 0.55f;
        }
        float n = s->Noise();
        s->hat_hp = n - s->hat_hp * 0.5f;
        float hat = (step % 2 == 1) ? s->hat_hp * Decay(table, step_t * 60.0f) * 0.06f : 0.0f;
        float music = (s->bass_low * 0.35f + s->pad_low * 0.5f + arp + kick + hat) * 0.8f;

        // Wind with slow gusts, and the main cannon's roar.
        float nl = s->Noise(), nr = s->Noise();
        float gust = 0.04f + 0.06f * (0.5f + 0.5f * Sine(table, (float)t * 0.111f));
        s->wind_l += (nl - s->wind_l) * gust;
        s->wind_r += (nr - s->wind_r) * gust;
        Advance(s->beam_phase, 48.0f / kRate);
        s->beam_low += (s->Noise() - s->beam_low) * 0.12f;
        float roar = (Saw(s->beam_phase) * 0.10f + s->beam_low * 0.9f) * beam;
        float left = music + s->wind_l * 0.7f * wind + roar, right = music + s->wind_r * 0.7f * wind + roar;

        // One-shots.
        float send = 0;
        for (Voice& v : s->voices) {
            if (v.sound < 0) continue;
            float a = v.age, x = 0;
            switch (v.sound) {
            case kSoundExplosion: {
                v.low += (s->Noise() - v.low) * 0.15f;
                v.phase += (40.0f + 60.0f * Decay(table, a * 6.0f)) / kRate;
                x = (v.low * 2.5f * Decay(table, a * 1.6f) + Sine(table, v.phase) * Decay(table, a * 3.5f)) * 0.9f;
                if (a > 4.0f) v.sound = -1;
                break;
            }
            case kSoundPassBy: {
                float env = Decay(table, (a - 0.35f) * (a - 0.35f) * 18.0f);
                float cutoff = 0.10f + 0.45f * env * v.pitch;
                v.low += (s->Noise() - v.low) * cutoff;
                v.phase += (90.0f * v.pitch * (a < 0.35f ? 1.15f : 0.87f)) / kRate;
                x = (v.low * 0.5f + Saw(v.phase) * 0.15f) * env;
                v.pan = v.pan * 0.9998f - 0.0001f;
                if (a > 1.2f) v.sound = -1;
                break;
            }
            case kSoundMissile: {
                v.low += (s->Noise() - v.low) * (0.6f * Decay(table, a * 1.5f) + 0.06f);
                x = v.low * Decay(table, a * 2.2f) * 1.6f;
                if (a > 2.0f) v.sound = -1;
                break;
            }
            case kSoundCharge: {
                float rise = a * 0.4f < 1 ? a * 0.4f : 1;
                v.phase += (38.0f + 210.0f * rise * rise) * v.pitch / kRate;
                x = (Saw(v.phase) * 0.3f + Sine(table, v.phase * 1.5f) * 0.4f) * rise *
                    (a < 2.5f ? 1 : Decay(table, (a - 2.5f) * 5));
                if (a > 3.5f) v.sound = -1;
                break;
            }
            case kSoundHorn: {
                v.phase += 41.0f * v.pitch / kRate;
                v.low += (Saw(v.phase) + Saw(v.phase * 1.498f) * 0.7f - v.low) * 0.06f;
                x = v.low * (1 - Decay(table, a * 3)) * Decay(table, a * 0.7f) * 1.3f;
                if (a > 5.0f) v.sound = -1;
                break;
            }
            case kSoundLaser: {
                v.phase += (320.0f + 1900.0f * Decay(table, a * 16)) * v.pitch / kRate;
                x = Saw(v.phase) * Decay(table, a * 13) * 0.4f;
                if (a > 0.5f) v.sound = -1;
                break;
            }
            default: {
                float crackle = (s->Noise() > 0.99f) ? s->Noise() : 0.0f;
                x = crackle * Decay(table, a * 2.0f) * 1.5f;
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
