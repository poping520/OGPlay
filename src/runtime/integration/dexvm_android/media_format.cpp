#include "media_native.h"

namespace ogplay::runtime::android_intrinsics::media {
namespace {
Ref Static(dx::Interpreter& vm, const char* owner, const char* name, const char* sig, std::vector<Value> args = {}) {
    auto type = vm.Linker().ResolveDescriptor(owner);
    auto result = vm.Call(vm.Linker().FindDirectMethod(type, name, sig).value(), args);
    if (result.exception.IsValid())
        throw dx::VmJavaThrow{vm.Linker().Class(result.exception_class).descriptor, result.exception_message,
                              result.exception};
    return result.value.ref;
}
}  // namespace

Ref DirectBuffer(dx::Interpreter& vm, int size) {
    auto buffer = Static(vm, "Ljava/nio/ByteBuffer;", "allocateDirect", "(I)Ljava/nio/ByteBuffer;", {Value::Int(size)});
    auto root = vm.ProtectReferences(std::array{buffer});
    auto order = Static(vm, "Ljava/nio/ByteOrder;", "nativeOrder", "()Ljava/nio/ByteOrder;");
    return CallAndroidMethod(vm, buffer, "order", "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;", {Value::Ref(order)})
        .ref;
}

Value FormatMap(dx::Interpreter& vm, const video::MediaFormat& f) {
    auto map = NewPlatformObject(vm, "Ljava/util/HashMap;", "()V", {});
    auto root = vm.ProtectReferences(std::array{map});
    auto put = [&](std::string key, Ref value) {
        auto guard = vm.ProtectReferences(std::array{value});
        (void)CallAndroidMethod(vm, map, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                                {Value::Ref(vm.NewStringUtf8(key)), Value::Ref(value)});
    };
    auto number = [&](const char* key, int n) {
        put(key, NewPlatformObject(vm, "Ljava/lang/Integer;", "(I)V", {Value::Int(n)}));
    };
    put("mime", vm.NewStringUtf8(f.mime));
    if (f.max_input) {
        put("durationUs", NewPlatformObject(vm, "Ljava/lang/Long;", "(J)V", {Value::Long(f.duration_us)}));
        number("max-input-size", f.max_input);
    }
    if (f.width) {
        number("width", f.width);
        number("height", f.height);
        if (f.mime == "video/raw") {
            number("stride", f.width);
            number("slice-height", f.height);
            number("color-format", 19);
            number("crop-left", 0);
            number("crop-top", 0);
            number("crop-right", f.width - 1);
            number("crop-bottom", f.height - 1);
        }
    }
    if (f.channels) {
        number("sample-rate", f.sample_rate);
        number("channel-count", f.channels);
    }
    for (size_t i = 0; i < f.csd.size(); ++i) {
        auto& bytes = f.csd[i];
        auto array = vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte,
                                                  static_cast<JniSize>(bytes.size()));
        std::memcpy(vm.Model().PrimitiveArrayBytes(array).data(), bytes.data(), bytes.size());
        put("csd-" + std::to_string(i),
            Static(vm, "Ljava/nio/ByteBuffer;", "wrap", "([B)Ljava/nio/ByteBuffer;", {Value::Ref(array)}));
    }
    return Value::Ref(map);
}

video::MediaFormat ReadFormat(Call& c) {
    auto& vm = c.vm;
    video::MediaFormat f;
    auto keys = c.arguments[0].ref, values = c.arguments[1].ref;
    Require(keys.IsValid() && values.IsValid() && vm.Model().ArrayLength(keys) == vm.Model().ArrayLength(values),
            argumentError);
    for (int i = 0; i < vm.Model().ArrayLength(keys); ++i) {
        auto key = vm.StringUtf8(vm.Model().GetObjectElement(keys, i));
        auto v = vm.Model().GetObjectElement(values, i);
        Require(v.IsValid(), argumentError);
        auto type = vm.Linker().Class(vm.Model().ObjectClass(v)).descriptor;
        if (key == "mime" && type == "Ljava/lang/String;")
            f.mime = vm.StringUtf8(v);
        else if (type == "Ljava/lang/Integer;") {
            int n = CallAndroidMethod(vm, v, "intValue", "()I").AsInt();
            if (key == "width") f.width = n;
            if (key == "height") f.height = n;
            if (key == "sample-rate") f.sample_rate = n;
            if (key == "channel-count") f.channels = n;
            if (key == "max-input-size") f.max_input = n;
        } else if (key == "csd-0" || key == "csd-1") {
            Require(vm.Buffers().IsBuffer(v), argumentError);
            auto view = vm.Buffers().Read(v);
            Require(!view.element_size_shift && view.limit - view.position <= 1024 * 1024, argumentError);
            auto bytes = vm.Buffers().Bytes(view, static_cast<uint32_t>(view.position),
                                            static_cast<uint32_t>(view.limit - view.position), false);
            auto index = static_cast<size_t>(key.back() - '0');
            if (f.csd.size() <= index) f.csd.resize(index + 1);
            f.csd[index].resize(bytes.size());
            if (!bytes.empty()) std::memcpy(f.csd[index].data(), bytes.data(), bytes.size());
        }
    }
    return f;
}
}  // namespace ogplay::runtime::android_intrinsics::media
