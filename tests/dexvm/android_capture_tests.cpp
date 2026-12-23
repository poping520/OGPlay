// Camera, AudioRecord and MediaRecorder on a device without capture hardware.

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <string>

#include "android_value_fixture.h"
#include "interpreter_backends.h"

using namespace ogplay::test::android_value;
using namespace ogplay::runtime;
using namespace ogplay::runtime::dexvm;

namespace {
std::string Exception(AndroidValueVm& f, const VmCallOutcome& outcome) {
    return outcome.exception.IsValid() ? f.linker.Class(outcome.exception_class).descriptor : std::string{};
}

constexpr auto kIllegalState = "Ljava/lang/IllegalStateException;";
constexpr auto kRuntimeException = "Ljava/lang/RuntimeException;";
}  // namespace

TEST_CASE("Camera reports no devices and refuses to open one") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        constexpr auto camera = "Landroid/hardware/Camera;";
        CHECK(f.Static(camera, "getNumberOfCameras", "()I").AsInt() == 0);
        CHECK_FALSE(f.Static(camera, "open", "()Landroid/hardware/Camera;").ref.IsValid());
        const auto opened = f.StaticOutcome(camera, "open", "(I)Landroid/hardware/Camera;", {VmValue::Int(0)});
        CHECK(Exception(f, opened) == kRuntimeException);
        CHECK(opened.exception_message == "Fail to connect to camera service");
        const auto info = f.New("Landroid/hardware/Camera$CameraInfo;");
        CHECK(Exception(f, f.StaticOutcome(camera, "getCameraInfo", "(ILandroid/hardware/Camera$CameraInfo;)V",
                                           {VmValue::Int(0), VmValue::Ref(info)})) == kRuntimeException);
        CHECK_FALSE(f.Static("Landroid/media/CamcorderProfile;", "get", "(I)Landroid/media/CamcorderProfile;",
                             {VmValue::Int(1)})
                        .ref.IsValid());
        // The half-built Camera is finalized like any other.
        static_cast<void>(f.vm.CollectGarbage("camera_open_failure"));
    }
}

TEST_CASE("AudioRecord sizes a buffer but stays uninitialized") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        constexpr auto type = "Landroid/media/AudioRecord;";
        const auto size =
            f.Static(type, "getMinBufferSize", "(III)I", {VmValue::Int(44100), VmValue::Int(16), VmValue::Int(2)});
        CHECK(size.AsInt() > 0);
        CHECK(f.Static(type, "getMinBufferSize", "(III)I", {VmValue::Int(1), VmValue::Int(16), VmValue::Int(2)})
                  .AsInt() == -2);
        const auto record =
            f.New(type, "(IIIII)V", {VmValue::Int(1), VmValue::Int(44100), VmValue::Int(16), VmValue::Int(2), size});
        const auto root = f.vm.ProtectReferences(std::array{record});
        CHECK(f.On(record, "getState", "()I").AsInt() == 0);
        CHECK(Exception(f, f.OnOutcome(record, "startRecording", "()V")) == kIllegalState);
        CHECK(Exception(f, f.OnOutcome(record, "getNotificationMarkerPosition", "()I")) == kIllegalState);
        f.On(record, "release", "()V");
    }
}

TEST_CASE("MediaRecorder accepts configuration in order and fails at start") {
    for (const auto backend : ogplay::test::InterpreterBackends()) {
        AndroidValueVm f(backend);
        const auto recorder = f.New("Landroid/media/MediaRecorder;");
        const auto descriptor = f.New("Ljava/io/FileDescriptor;");
        const auto roots = f.vm.ProtectReferences(std::array{recorder, descriptor});
        const auto call = [&](const char* name, const std::int32_t value) {
            return Exception(f, f.OnOutcome(recorder, name, "(I)V", {VmValue::Int(value)}));
        };
        const auto run = [&](const char* name) { return Exception(f, f.OnOutcome(recorder, name, "()V")); };
        const auto configure = [&] {
            CHECK(call("setAudioSource", 1).empty());
            CHECK(call("setAudioSource", 1) == kIllegalState);
            CHECK(call("setOutputFormat", 1).empty());
            CHECK(call("setVideoEncoder", 2) == kIllegalState);
            CHECK(call("setAudioEncoder", 1).empty());
            f.On(recorder, "setOutputFile", "(Ljava/io/FileDescriptor;)V", {VmValue::Ref(descriptor)});
        };
        CHECK(call("setOutputFormat", 1) == kIllegalState);
        CHECK(call("setAudioSource", 99) == "Ljava/lang/IllegalArgumentException;");
        configure();
        CHECK(run("start") == kIllegalState);
        CHECK(run("prepare") == "Ljava/io/IOException;");  // The descriptor is not open.

        const auto field = f.linker.FindFieldRecursive(f.model.ObjectClass(descriptor), "descriptor", "I");
        REQUIRE(field);
        f.model.InstanceSlots(descriptor)[f.linker.Field(*field).slot].bits = 7;
        CHECK(run("prepare").empty());
        CHECK(f.On(recorder, "getMaxAmplitude", "()I").AsInt() == 0);
        const auto started = f.OnOutcome(recorder, "start", "()V");
        CHECK(Exception(f, started) == kRuntimeException);
        CHECK(started.exception_message == "start failed.");
        CHECK(run("stop") == kIllegalState);
        CHECK(run("prepare") == kIllegalState);

        // reset() returns to the idle state; release() ends the recorder.
        CHECK(run("reset").empty());
        configure();
        CHECK(run("release").empty());
        CHECK(call("setAudioSource", 1) == kIllegalState);
    }
}
