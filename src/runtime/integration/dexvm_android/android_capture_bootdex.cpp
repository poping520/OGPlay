// Capture natives of the simulated device, which has no camera and no usable
// microphone. ROM Camera/AudioRecord/MediaRecorder keep their API19 Java; the
// natives fail where core/jni and media/jni fail on such a device.

#include <array>
#include <cstdint>
#include <string>
#include <utility>

#include "catalog.h"

namespace ogplay::runtime::android_intrinsics {
namespace {

constexpr auto kPrivNat = dx::kAccPrivate | dx::kAccNative;
constexpr auto kPrivNatFin = kPrivNat | dx::kAccFinal;
constexpr auto kPrivStatNatFin = kPrivNatFin | dx::kAccStatic;
constexpr auto kPubNat = dx::kAccPublic | dx::kAccNative;
constexpr auto kPubStatNat = kPubNat | dx::kAccStatic;

[[nodiscard]] dx::VmValue NoValue(dx::IntrinsicContext&) {
    return dx::VmValue::Void();
}

[[noreturn]] void Throw(const char* type, const std::string& message) {
    throw dx::VmJavaThrow{type, message};
}

constexpr auto kIllegalState = "Ljava/lang/IllegalStateException;";
constexpr auto kIllegalArgument = "Ljava/lang/IllegalArgumentException;";
constexpr auto kRuntimeException = "Ljava/lang/RuntimeException;";
constexpr auto kIoException = "Ljava/io/IOException;";

[[nodiscard]] dx::Slot& FieldSlot(dx::IntrinsicContext& call, const dx::VmObjectRef object, const char* name,
                                  const char* descriptor) {
    const auto field = call.vm.Linker().FindFieldRecursive(call.vm.Model().ObjectClass(object), name, descriptor);
    if (!field) throw dx::DexVmError(dx::DexVmErrorReason::internal_invariant, std::string(name) + " is missing");
    return call.vm.Model().InstanceSlots(object)[call.vm.Linker().Field(*field).slot];
}

// libmedia MediaRecorder state, kept whole in the ROM object's mNativeContext:
// media_recorder_states in the low bits, then the mIs*Set flags. `alive` keeps the
// ERROR state (0) distinct from a released recorder.
struct Recorder final {
    enum : std::uint32_t {
        idle = 1U << 0U,
        initialized = 1U << 1U,
        configured = 1U << 2U,
        prepared = 1U << 3U,
        states = 0x1FU,
        audio_source = 1U << 5U,
        video_source = 1U << 6U,
        audio_encoder = 1U << 7U,
        video_encoder = 1U << 8U,
        output_file = 1U << 9U,
        alive = 1U << 10U,
    };

    std::uint32_t& bits;

    explicit Recorder(dx::IntrinsicContext& call) : bits(FieldSlot(call, call.receiver, "mNativeContext", "I").bits) {}

    [[nodiscard]] bool Has(const std::uint32_t mask) const { return (bits & mask) != 0U; }

    // INVALID_OPERATION is always a message-less IllegalStateException.
    void Require(const bool allowed) const {
        if (!allowed || !Has(alive)) Throw(kIllegalState, {});
    }

    void Enter(const std::uint32_t state) { bits = (bits & ~states) | state; }
};

void RequireRange(const std::int32_t value, const std::int32_t end, const char* message) {
    if (value < 0 || value >= end) Throw(kIllegalArgument, message);
}

dx::VmValue SetSource(dx::IntrinsicContext& call, const std::uint32_t source) {
    Recorder recorder(call);
    recorder.Require(!recorder.Has(source) && recorder.Has(Recorder::idle | Recorder::initialized));
    recorder.Enter(Recorder::initialized);
    recorder.bits |= source;
    return dx::VmValue::Void();
}

dx::VmValue SetEncoder(dx::IntrinsicContext& call, const std::uint32_t source, const std::uint32_t encoder) {
    Recorder recorder(call);
    recorder.Require(recorder.Has(source) && !recorder.Has(encoder) && recorder.Has(Recorder::configured));
    recorder.bits |= encoder;
    return dx::VmValue::Void();
}

dx::VmValue SetVideoParameter(dx::IntrinsicContext& call) {
    const Recorder recorder(call);
    recorder.Require(recorder.Has(Recorder::configured) && recorder.Has(Recorder::video_source));
    return dx::VmValue::Void();
}

dx::VmValue SetParameter(dx::IntrinsicContext& call) {
    const Recorder recorder(call);
    recorder.Require(recorder.Has(Recorder::idle | Recorder::initialized | Recorder::configured));
    return dx::VmValue::Void();
}

dx::VmValue Release(dx::IntrinsicContext& call) {
    FieldSlot(call, call.receiver, "mNativeContext", "I").bits = 0;
    return dx::VmValue::Void();
}

dx::VmValue Prepare(dx::IntrinsicContext& call) {
    const auto surface = dx::VmObjectRef{FieldSlot(call, call.receiver, "mSurface", "Landroid/view/Surface;").bits};
    if (surface.IsValid()) {
        if (CallAndroidMethod(call.vm, surface, "isValid", "()Z").AsInt() == 0)
            Throw(kIoException, "invalid preview surface");
        SetVideoParameter(call);
    }
    Recorder recorder(call);
    recorder.Require(recorder.Has(Recorder::configured) &&
                     recorder.Has(Recorder::audio_source) == recorder.Has(Recorder::audio_encoder) &&
                     recorder.Has(Recorder::video_source) == recorder.Has(Recorder::video_encoder));
    recorder.Enter(Recorder::prepared);
    return dx::VmValue::Void();
}

}  // namespace

Decl Declare_android_hardware_Camera_Natives(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/hardware/Camera;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod(
        "getNumberOfCameras", "()I", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); }, kPubStatNat);
    builder.StaticMethod(
        "_getCameraInfo", "(ILandroid/hardware/Camera$CameraInfo;)V",
        [](dx::IntrinsicContext&) -> dx::VmValue { Throw(kRuntimeException, "Fail to get camera info"); },
        kPrivNat | dx::kAccStatic);
    // No Camera leaves its constructor, so only the finalizer's release can follow.
    builder.DirectMethod(
        "native_setup", "(Ljava/lang/Object;ILjava/lang/String;)V",
        [](dx::IntrinsicContext&) -> dx::VmValue { Throw(kRuntimeException, "Fail to connect to camera service"); },
        kPrivNatFin);
    builder.DirectMethod("native_release", "()V", NoValue, kPrivNatFin);
    return std::move(builder).Build();
}

Decl Declare_android_media_CamcorderProfile_Natives(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/media/CamcorderProfile;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod("native_init", "()V", NoValue, kPrivStatNatFin);
    builder.StaticMethod(
        "native_has_camcorder_profile", "(II)Z", [](dx::IntrinsicContext&) { return dx::VmValue::Int(0); },
        kPrivStatNatFin);
    builder.StaticMethod(
        "native_get_camcorder_profile", "(II)Landroid/media/CamcorderProfile;",
        [](dx::IntrinsicContext&) -> dx::VmValue {
            Throw(kRuntimeException, "Error retrieving camcorder profile params");
        },
        kPrivStatNatFin);
    return std::move(builder).Build();
}

// The input configuration is known but no record track opens, as for an app the
// audio server refuses to record: getMinBufferSize stays positive (games size
// buffers from it unchecked) and the constructor leaves STATE_UNINITIALIZED.
Decl Declare_android_media_AudioRecord_Natives(const Context&) {
    constexpr std::int32_t kNativeInitFailed = -20;
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/media/AudioRecord;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod(
        "native_get_min_buff_size", "(III)I",
        [](dx::IntrinsicContext& call) {
            const auto rate = call.arguments[0].AsInt();
            if (rate < 4000 || rate > 48000) return dx::VmValue::Int(0);
            const auto frame_bytes = call.arguments[1].AsInt() * (call.arguments[2].AsInt() == 2 ? 2 : 1);
            return dx::VmValue::Int(rate / 10 * frame_bytes);
        },
        kPrivStatNatFin);
    builder.DirectMethod(
        "native_setup", "(Ljava/lang/Object;IIIII[I)I",
        [](dx::IntrinsicContext&) { return dx::VmValue::Int(kNativeInitFailed); }, kPrivNatFin);
    for (const auto* name : {"native_release", "native_finalize"})
        builder.DirectMethod(name, "()V", NoValue, kPrivNatFin);
    // The only natives ROM Java reaches without checking STATE_INITIALIZED.
    for (const auto& [name, caller] :
         std::array{std::pair{"native_get_marker_pos", "getMarkerPosition()"},
                    std::pair{"native_get_pos_update_period", "getPositionUpdatePeriod()"}}) {
        builder.DirectMethod(
            name, "()I",
            [caller](dx::IntrinsicContext&) -> dx::VmValue {
                Throw(kIllegalState, std::string("Unable to retrieve AudioRecord pointer for ") + caller);
            },
            kPrivNatFin);
    }
    return std::move(builder).Build();
}

// Configuration follows the API19 libmedia state machine; start() is where a
// recorder without a capture device fails, with the exception apps handle.
Decl Declare_android_media_MediaRecorder_Natives(const Context&) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/media/MediaRecorder;", "Ljava/lang/Object;");
    builder.MergesBootClass();
    builder.StaticMethod("native_init", "()V", NoValue, kPrivStatNatFin);
    builder.DirectMethod(
        "native_setup", "(Ljava/lang/Object;Ljava/lang/String;)V",
        [](dx::IntrinsicContext& call) {
            Recorder(call).bits = Recorder::alive | Recorder::idle;
            return dx::VmValue::Void();
        },
        kPrivNatFin);
    builder.DirectMethod("native_finalize", "()V", Release, kPrivNatFin);
    builder.VirtualMethod("release", "()V", Release, kPubNat);
    builder.DirectMethod(
        "native_reset", "()V",
        [](dx::IntrinsicContext& call) {
            Recorder recorder(call);
            recorder.Require(true);
            recorder.bits = Recorder::alive | Recorder::idle;
            return dx::VmValue::Void();
        },
        kPrivNat);
    builder.VirtualMethod(
        "setCamera", "(Landroid/hardware/Camera;)V",
        [](dx::IntrinsicContext& call) -> dx::VmValue {
            if (!call.arguments[0].ref.IsValid())
                Throw("Ljava/lang/NullPointerException;", "camera object is a NULL pointer");
            Throw(kRuntimeException, "Method called after release()");
        },
        kPubNat);
    builder.VirtualMethod(
        "setAudioSource", "(I)V",
        [](dx::IntrinsicContext& call) {
            RequireRange(call.arguments[0].AsInt(), 9, "Invalid audio source");
            return SetSource(call, Recorder::audio_source);
        },
        kPubNat);
    builder.VirtualMethod(
        "setVideoSource", "(I)V",
        [](dx::IntrinsicContext& call) {
            RequireRange(call.arguments[0].AsInt(), 3, "Invalid video source");
            return SetSource(call, Recorder::video_source);
        },
        kPubNat);
    builder.VirtualMethod(
        "setOutputFormat", "(I)V",
        [](dx::IntrinsicContext& call) {
            const auto format = call.arguments[0].AsInt();
            RequireRange(format, 9, "Invalid output format");
            Recorder recorder(call);
            // Formats 3 to 6 carry audio only.
            recorder.Require(recorder.Has(Recorder::initialized) &&
                             !(recorder.Has(Recorder::video_source) && format >= 3 && format <= 6));
            recorder.Enter(Recorder::configured);
            return dx::VmValue::Void();
        },
        kPubNat);
    builder.VirtualMethod(
        "setAudioEncoder", "(I)V",
        [](dx::IntrinsicContext& call) {
            RequireRange(call.arguments[0].AsInt(), 6, "Invalid audio encoder");
            return SetEncoder(call, Recorder::audio_source, Recorder::audio_encoder);
        },
        kPubNat);
    builder.VirtualMethod(
        "setVideoEncoder", "(I)V",
        [](dx::IntrinsicContext& call) {
            RequireRange(call.arguments[0].AsInt(), 4, "Invalid video encoder");
            return SetEncoder(call, Recorder::video_source, Recorder::video_encoder);
        },
        kPubNat);
    builder.VirtualMethod(
        "setVideoSize", "(II)V",
        [](dx::IntrinsicContext& call) {
            if (call.arguments[0].AsInt() <= 0 || call.arguments[1].AsInt() <= 0)
                Throw(kIllegalArgument, "invalid video size");
            return SetVideoParameter(call);
        },
        kPubNat);
    builder.VirtualMethod(
        "setVideoFrameRate", "(I)V",
        [](dx::IntrinsicContext& call) {
            if (call.arguments[0].AsInt() <= 0) Throw(kIllegalArgument, "invalid frame rate");
            return SetVideoParameter(call);
        },
        kPubNat);
    builder.VirtualMethod("setMaxDuration", "(I)V", SetParameter, kPubNat);
    builder.VirtualMethod("setMaxFileSize", "(J)V", SetParameter, kPubNat);
    builder.DirectMethod("setParameter", "(Ljava/lang/String;)V", SetParameter, kPrivNat);
    builder.DirectMethod(
        "_setOutputFile", "(Ljava/io/FileDescriptor;JJ)V",
        [](dx::IntrinsicContext& call) {
            const auto descriptor = call.arguments[0].ref;
            if (!descriptor.IsValid()) Throw(kIllegalArgument, {});
            Recorder recorder(call);
            recorder.Require(!recorder.Has(Recorder::output_file) && recorder.Has(Recorder::configured));
            if (static_cast<std::int32_t>(FieldSlot(call, descriptor, "descriptor", "I").bits) < 0)
                Throw(kIoException, "setOutputFile failed.");
            recorder.bits |= Recorder::output_file;
            return dx::VmValue::Void();
        },
        kPrivNat);
    builder.DirectMethod("_prepare", "()V", Prepare, kPrivNat);
    builder.VirtualMethod(
        "start", "()V",
        [](dx::IntrinsicContext& call) -> dx::VmValue {
            Recorder recorder(call);
            recorder.Require(recorder.Has(Recorder::prepared));
            recorder.Enter(0);
            Throw(kRuntimeException, "start failed.");
        },
        kPubNat);
    // Recording never starts, so stop() is always an invalid operation.
    builder.VirtualMethod(
        "stop", "()V", [](dx::IntrinsicContext&) -> dx::VmValue { Throw(kIllegalState, {}); }, kPubNat);
    builder.VirtualMethod(
        "getMaxAmplitude", "()I",
        [](dx::IntrinsicContext& call) {
            const Recorder recorder(call);
            recorder.Require(recorder.Has(Recorder::states));
            return dx::VmValue::Int(0);
        },
        kPubNat);
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics
