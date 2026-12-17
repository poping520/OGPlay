#include "media_native.h"

namespace ogplay::runtime::android_intrinsics {
using namespace media;

Decl Declare_android_media_MediaCodecList_Natives(const Context&) {
    auto b = dx::IntrinsicClassBuilder::Class("Landroid/media/MediaCodecList;", "Ljava/lang/Object;");
    Init(b);
    constexpr auto flags = dx::kAccStatic | dx::kAccFinal | dx::kAccNative;
    auto lookup = [](Call& c) -> const video::DecoderInfo& {
        auto index = static_cast<size_t>(c.arguments[0].AsInt());
        Require(index < video::MediaDecoders().size(), argumentError);
        return video::MediaDecoders()[index];
    };
    b.StaticMethod(
        "getCodecCount", "()I", [](Call&) { return Value::Int(static_cast<int>(video::MediaDecoders().size())); },
        flags | dx::kAccPublic);
    b.StaticMethod(
        "getCodecName", "(I)Ljava/lang/String;", [lookup](Call& c) { return MakeString(c, lookup(c).name); }, flags);
    b.StaticMethod("isEncoder", "(I)Z", [](Call&) { return Value::Int(0); }, flags);
    b.StaticMethod(
        "findCodecByName", "(Ljava/lang/String;)I",
        [](Call& c) {
            Require(c.arguments[0].ref.IsValid(), argumentError);
            auto name = c.vm.StringUtf8(c.arguments[0].ref);
            int i = 0;
            for (auto& info : video::MediaDecoders()) {
                if (info.name == name) return Value::Int(i);
                ++i;
            }
            return Value::Int(-1);
        },
        flags);
    b.StaticMethod(
        "getSupportedTypes", "(I)[Ljava/lang/String;",
        [lookup](Call& c) {
            auto array = NewServiceArray(c.vm, "[Ljava/lang/String;", 1);
            auto guard = c.vm.ProtectReferences(std::array{array});
            c.vm.Model().SetObjectElement(array, 0, c.vm.NewStringUtf8(lookup(c).mime));
            return Value::Ref(array);
        },
        flags);
    b.StaticMethod(
        "getCodecCapabilities", "(ILjava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;",
        [lookup](Call& c) {
            auto& info = lookup(c);
            auto& vm = c.vm;
            Require(c.arguments[1].ref.IsValid() && vm.StringUtf8(c.arguments[1].ref) == info.mime, argumentError);
            auto caps = vm.NewIntrinsicInstance("Landroid/media/MediaCodecInfo$CodecCapabilities;");
            auto guard = vm.ProtectReferences(std::array{caps});
            auto set = [&](const char* key, const char* type, Ref value) {
                auto field = vm.Linker().FindFieldRecursive(vm.Model().ObjectClass(caps), key, type).value();
                vm.Model().InstanceSlots(caps)[vm.Linker().Field(field).slot] = {value.Value(), dx::SlotTag::ref};
            };
            constexpr auto levels = "[Landroid/media/MediaCodecInfo$CodecProfileLevel;";
            set("profileLevels", levels, NewServiceArray(vm, levels));
            bool video = info.mime.starts_with("video/");
            auto colors = vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[I"), JniPrimitiveKind::integer,
                                                       video ? 1 : 0);
            if (video) vm.Model().SetPrimitiveElement(colors, 0, 19);
            set("colorFormats", "[I", colors);
            return Value::Ref(caps);
        },
        flags);
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
