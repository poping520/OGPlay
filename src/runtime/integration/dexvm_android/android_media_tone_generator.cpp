#include "media_native.h"

#include "ogplay/audio/tone_generator.h"

namespace ogplay::runtime::android_intrinsics {
using namespace media;

namespace {
constexpr auto kRuntimeError = "Ljava/lang/RuntimeException;";

struct Tone final : DexVmAndroidContext::MediaNative {
    Tone(audio::ToneGeneratorMixer& source, const std::int32_t stream, const float gain)
        : mixer(source), id(source.Create(stream, gain)) {}

    void Trace(const dx::VmRootVisitor&) const override {}

    void Retire() override { mixer.Destroy(id); }

    audio::ToneGeneratorMixer& mixer;
    const audio::ToneGeneratorMixer::ToneId id;
};

[[nodiscard]] std::shared_ptr<Tone> LiveTone(Call& c, const Context& context) {
    const auto found = context->media_natives.find(c.receiver.Value());
    if (found == context->media_natives.end())
        throw dx::VmJavaThrow{kRuntimeError, "Method called after release()"};
    return std::static_pointer_cast<Tone>(found->second);
}

[[nodiscard]] std::uint64_t Now(const Context& context) {
    return static_cast<std::uint64_t>(context->uptime_nanos.load());
}
}  // namespace

Decl Declare_android_media_ToneGenerator_Natives(const Context& context) {
    auto b = dx::IntrinsicClassBuilder::Class("Landroid/media/ToneGenerator;", "Ljava/lang/Object;");
    b.MergesBootClass();
    b.DirectMethod(
        "native_setup", "(II)V",
        [context](Call& c) {
            // AUDIO_STREAM_DEFAULT plays as music; AudioTrack::set rejects the other values.
            const auto stream = c.arguments[0].AsInt() == -1 ? 3 : c.arguments[0].AsInt();
            SetOwner(c, context, nullptr);
            if (stream < 0 || static_cast<std::size_t>(stream) >= context->stream_gain.size())
                throw dx::VmJavaThrow{kRuntimeError, "Init failed"};
            SetOwner(c, context,
                     std::make_shared<Tone>(context->tones, stream,
                                            audio::ToneGeneratorMixer::VolumeGain(c.arguments[1].AsInt())));
            return Value::Void();
        },
        privFinal);
    b.VirtualMethod(
        "startTone", "(II)Z",
        [context](Call& c) {
            const auto tone = LiveTone(c, context);
            return Value::Int(
                tone->mixer.Start(tone->id, c.arguments[0].AsInt(), c.arguments[1].AsInt(), Now(context)) ? 1 : 0);
        },
        pub);
    b.VirtualMethod(
        "stopTone", "()V",
        [context](Call& c) {
            const auto tone = LiveTone(c, context);
            tone->mixer.Stop(tone->id, Now(context));
            return Value::Void();
        },
        pub);
    b.VirtualMethod(
        "getAudioSessionId", "()I",
        [context](Call& c) {
            static_cast<void>(LiveTone(c, context));
            return Value::Int(1);  // the session AudioTrack reports
        },
        pubFinal);
    const auto release = [context](Call& c) {
        SetOwner(c, context, nullptr);
        return Value::Void();
    };
    b.VirtualMethod("release", "()V", release, pub);
    b.DirectMethod("native_finalize", "()V", release, privFinal);
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {
void MixAndroidTonesIntoAccumulator(DexVmAndroidContext& context, const std::span<std::int64_t> interleaved_stereo,
                                    const std::uint32_t output_rate) {
    std::array<float, 10> gains{};
    {
        std::scoped_lock policy(context.audio_policy_mutex);
        gains = context.stream_gain;
    }
    context.tones.MixIntoAccumulator(interleaved_stereo, output_rate, gains);
}
}  // namespace ogplay::runtime
