#include "ogplay/hal/native_window.h"
#include "ogplay/base/cpu_time.h"
#include "rom_window.h"
#include "ogplay/runtime/dexvm/vm_monitors.h"
#include "ogplay/runtime/raster/bitmap.h"
// DVM-80: API-family translation unit. Physical consolidation only.

// ---- migrated from javax_microedition_khronos_egl.cpp ----
#include "catalog.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <functional>
#include <numbers>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include <cstring>
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "generated/java_gles_surface.inc"

namespace ogplay::runtime::android_intrinsics {
namespace {

constexpr std::int32_t kBadNativeWindow = 0x300B;
constexpr std::int32_t kBadParameter = 0x300C;
constexpr std::int32_t kNone = 0x3038;

[[nodiscard]] dx::VmValue Bool(const bool value) {
    return dx::VmValue::Int(value ? 1 : 0);
}

void Record(dx::IntrinsicContext& call, const std::string& id) {
    if (auto* ledger = call.vm.Ledger(); ledger != nullptr) {
        ledger->RecordUnimplemented(id, 0);
    }
}

[[noreturn]] void ModelFailure(dx::IntrinsicContext& call, const std::string& detail) {
    Record(call, "dexvm.egl_facade.model");
    throw std::runtime_error("EGL facade model violation: " + detail);
}

[[nodiscard]] std::uint64_t EglThreadId(dx::IntrinsicContext& call, const Context& context) {
    if (context->native_thread_for_context) return context->native_thread_for_context(call.vm.CurrentContextToken());
    if (call.vm.AttachedThreadRuntime() != nullptr) {
        const auto current = call.vm.Threads().CurrentThreadObject();
        if (current.IsValid()) return call.vm.Threads().ThreadId(current);
    }
    return static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

[[nodiscard]] std::uint32_t NativeGles(dx::IntrinsicContext& call, const Context& context, const gles::GlesApi api,
                                       const std::string_view name, const std::span<const std::uint32_t> arguments) {
    return context->session->InvokeManagedGles(api, name, arguments, EglThreadId(call, context));
}

[[nodiscard]] std::uint32_t NativeEgl(dx::IntrinsicContext& call, const Context& context, const std::string_view name,
                                      const std::span<const std::uint32_t> arguments) {
    if (context->session == nullptr) {
        ModelFailure(call, "Java EGL native registry is unavailable");
    }
    const auto thread = EglThreadId(call, context);
    if (name != "eglSwapBuffers") return context->session->InvokeManagedEgl(name, arguments, thread);

    // The boundary swap uses resolved handles and has its own graphics lock.
    // Reacquire the VM only after the boundary has released that lock.
    auto& lock = call.vm.ExecutionLock();
    const auto depth = lock.ReleaseForBlocking(false);
    std::uint32_t result;
    try {
        result = context->session->InvokeManagedEgl(name, arguments, thread);
    } catch (...) {
        lock.ReacquireAfterBlocking(depth, false);
        throw;
    }
    lock.ReacquireAfterBlocking(depth, false);
    return result;
}

void LatchEglError(dx::IntrinsicContext& call, const Context& context, const std::uint32_t error) {
    if (context->session != nullptr) {
        context->session->LatchManagedEglError(EglThreadId(call, context), error);
    } else {
        ModelFailure(call, "Java EGL native registry is unavailable");
    }
}

template <typename Function>
auto WithIntArray(dx::IntrinsicContext& call, const Context& context, const dx::VmObjectRef array, const bool copy_back,
                  Function&& function) {
    using Result = std::invoke_result_t<Function, std::uint32_t>;
    if (!array.IsValid()) return static_cast<Result>(function(0U));
    static_cast<void>(context);
    static_cast<void>(copy_back);
    return static_cast<Result>(function(call.vm.Model().PrimitiveArrayAddress(array).Value()));
}

}  // namespace

namespace {

// Like the API 19 JNI: the native entry decides by the calling thread's current context, and a
// NULL result (no context, or a name latched as GL_INVALID_ENUM) stays a Java null.
[[nodiscard]] dx::VmValue NativeGlesString(dx::IntrinsicContext& call, const Context& context, const gles::GlesApi api,
                                           const std::string_view name, const std::span<const std::uint32_t> args) {
    const memory::GuestAddress address{NativeGles(call, context, api, name, args)};
    if (address.Value() == 0U) return dx::VmValue::Ref(dx::VmObjectRef{});
    std::string value;
    for (std::uint32_t offset = 0;; ++offset) {
        const auto* byte = context->session->GuestMemory().Resolve(address.Add(offset), 1U, false);
        if (byte == nullptr) ModelFailure(call, "GLES string is outside guest memory");
        if (*byte == std::byte{}) break;
        value.push_back(std::to_integer<char>(*byte));
    }
    return MakeString(call, value);
}

[[nodiscard]] std::vector<std::string> GlParameterTypes(const std::string_view descriptor) {
    std::vector<std::string> result;
    for (std::size_t cursor = 1; cursor < descriptor.find(')');) {
        const auto start = cursor;
        while (descriptor[cursor] == '[')
            ++cursor;
        if (descriptor[cursor] == 'L') {
            cursor = descriptor.find(';', cursor) + 1U;
        } else {
            ++cursor;
        }
        result.emplace_back(descriptor.substr(start, cursor - start));
    }
    return result;
}

[[nodiscard]] bool GlWritesPointer(const std::string_view name) {
    return name.starts_with("glGet") || name.starts_with("glGen") || name.starts_with("glRead") ||
           name.starts_with("glQuery");
}

[[nodiscard]] std::uint32_t ArrayElementSize(const char descriptor) {
    switch (descriptor) {
    case 'Z':
    case 'B': return 1U;
    case 'C':
    case 'S': return 2U;
    case 'I':
    case 'F': return 4U;
    case 'J':
    case 'D': return 8U;
    default: throw std::invalid_argument("unsupported GLES primitive array");
    }
}

[[nodiscard]] std::int32_t ManagedGlQueryInt(dx::IntrinsicContext& call, const Context& context,
                                             const gles::GlesApi api, const std::string_view name,
                                             const std::uint32_t object, const std::uint32_t parameter) {
    static_cast<void>(call);
    std::array<std::byte, 4> bytes{};
    std::vector<std::byte> output;
    static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
        bytes, true,
        [&](const memory::GuestAddress address) {
            const std::array args{object, parameter, address.Value()};
            return NativeGles(call, context, api, name, args);
        },
        &output));
    std::uint32_t value{};
    for (std::size_t index = 0; index < 4U; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(output[index])) << (index * 8U);
    }
    return static_cast<std::int32_t>(value);
}

memory::GuestAddress JavaIntOutputAddress(dx::IntrinsicContext& call, dx::VmObjectRef output, std::int32_t offset) {
    if (!output.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "GLES integer output is null"};
    if (call.vm.Buffers().IsBuffer(output)) {
        const auto view = call.vm.Buffers().Read(output);
        if (view.element != dx::NioElementKind::int_value || offset < 0 || offset >= view.limit - view.position ||
            !view.current_address)
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "GLES IntBuffer has no remaining element"};
        if (view.read_only)
            throw dx::VmJavaThrow{"Ljava/nio/ReadOnlyBufferException;", "GLES integer output is read-only"};
        return view.current_address->Add(static_cast<std::uint32_t>(offset) * 4U);
    }
    const auto length = call.vm.Model().ArrayLength(output);
    if (offset < 0 || offset >= length)
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                              "GLES integer output offset is outside the array"};
    return call.vm.Model().PrimitiveArrayAddress(output).Add(static_cast<std::uint32_t>(offset) * 4U);
}

[[nodiscard]] std::string ManagedGlObjectString(dx::IntrinsicContext& call, const Context& context,
                                                const gles::GlesApi api, const std::string_view get_name,
                                                const std::string_view query_name, const std::uint32_t object,
                                                const std::uint32_t length_parameter) {
    const auto maximum = std::max(1, ManagedGlQueryInt(call, context, api, query_name, object, length_parameter));
    std::vector<std::byte> bytes(static_cast<std::size_t>(maximum));
    std::vector<std::byte> output;
    static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
        bytes, true,
        [&](const memory::GuestAddress address) {
            const std::array args{object, static_cast<std::uint32_t>(maximum), 0U, address.Value()};
            return NativeGles(call, context, api, get_name, args);
        },
        &output));
    const auto terminator = std::ranges::find(output, std::byte{});
    return std::string(reinterpret_cast<const char*>(output.data()),
                       static_cast<std::size_t>(terminator - output.begin()));
}

// A Java GLES method's signature and catalog entry, parsed once when the class is declared.
struct GlesBinding final {
    enum class Argument : std::uint8_t { word, wide, string, array, reference };
    enum class Result : std::uint8_t { none, word, unsupported };

    gles::GlesApi api;
    std::string name, descriptor;
    std::optional<gles::GlesThunkId> function;
    std::vector<std::string> types;
    std::vector<Argument> arguments;
    std::vector<std::uint32_t> element_sizes;  // zero except for primitive arrays
    Result result;
    bool copy_back;

    GlesBinding(const gles::GlesApi gles_api, std::string method, std::string signature)
        : api(gles_api), name(std::move(method)), descriptor(std::move(signature)),
          function(gles::FindGlesFunction(api, name)), types(GlParameterTypes(descriptor)),
          copy_back(GlWritesPointer(name)) {
        for (const auto& type : types) {
            std::uint32_t element_size = 0;
            auto argument = Argument::reference;
            if (type == "J" || type == "D") {
                argument = Argument::wide;
            } else if (type.size() == 1U) {
                argument = Argument::word;
            } else if (type == "Ljava/lang/String;") {
                argument = Argument::string;
            } else if (type.front() == '[' && type.size() == 2U) {
                argument = Argument::array;
                element_size = ArrayElementSize(type[1]);
            }
            arguments.push_back(argument);
            element_sizes.push_back(element_size);
        }
        const auto returns = descriptor.substr(descriptor.find(')') + 1U);
        result = returns == "V" ? Result::none : returns == "I" || returns == "Z" ? Result::word : Result::unsupported;
    }
};

// ABI words of one call. Alignment padding at most doubles the parameter count.
struct GlesWords final {
    std::array<std::uint32_t, 32> values;
    std::size_t size{};

    void Push(const std::uint32_t word) {
        if (size == values.size()) throw std::invalid_argument("Java GLES call has too many ABI words");
        values[size++] = word;
    }
};

dx::IntrinsicHandler DirectGlesHandler(const Context& context, std::shared_ptr<const GlesBinding> binding) {
    return [context, binding = std::move(binding)](dx::IntrinsicContext& call) {
        if (context->session == nullptr) ModelFailure(call, "guest session is absent");
        using Argument = GlesBinding::Argument;
        const auto& method = *binding;
        if (!method.function.has_value()) {
            Record(call, "dexvm.java_gles." + method.name + method.descriptor);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                  "Java GLES method is outside the native API 19 catalog"};
        }
        GlesWords words;
        std::vector<dx::TemporaryGuestMemory> strings;
        for (std::size_t index = 0; index < method.arguments.size(); ++index) {
            const auto argument = method.arguments[index];
            const auto& value = call.arguments[index];
            if (argument == Argument::word) {
                words.Push(value.cat1);
                continue;
            }
            if (argument == Argument::wide) {
                if ((words.size & 1U) != 0U) words.Push(0U);
                words.Push(static_cast<std::uint32_t>(value.wide));
                words.Push(static_cast<std::uint32_t>(value.wide >> 32U));
                continue;
            }
            if (!value.ref.IsValid()) {
                words.Push(0U);
                continue;
            }
            if (argument == Argument::string) {
                const auto text = call.vm.StringUtf8(value.ref);
                strings.push_back(
                    context->session->GuestMemory().Borrow(std::as_bytes(std::span{text.c_str(), text.size() + 1U})));
                words.Push(strings.back().Address().Value());
                continue;
            }
            if (argument == Argument::array) {
                std::int32_t offset{};
                const auto array_index = index;
                if (index + 1U < method.types.size() && method.types[index + 1U] == "I") {
                    offset = call.arguments[++index].AsInt();
                }
                const auto length = call.vm.Model().ArrayLength(value.ref);
                if (offset < 0 || offset > length) {
                    throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                          "Java GLES array offset is outside the array"};
                }
                words.Push(call.vm.Model()
                               .PrimitiveArrayAddress(value.ref)
                               .Add(static_cast<std::uint32_t>(offset) * method.element_sizes[array_index])
                               .Value());
                continue;
            }
            if (!call.vm.Buffers().IsBuffer(value.ref)) {
                Record(call, "dexvm.java_gles.argument." + method.types[index]);
                throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                      "Java GLES reference argument is unsupported"};
            }
            const auto view = call.vm.Buffers().Read(value.ref);
            if (method.copy_back && view.read_only)
                throw dx::VmJavaThrow{"Ljava/nio/ReadOnlyBufferException;", "read-only GLES output"};
            if (!view.current_address)
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "GLES Buffer has no payload"};
            words.Push(view.current_address->Value());
        }
        std::uint32_t result{};
        try {
            result = context->session->InvokeManagedGles(
                method.api, *method.function, std::span{words.values}.first(words.size), EglThreadId(call, context));
        } catch (const std::invalid_argument&) {
            Record(call, "dexvm.java_gles.signature." + method.name + method.descriptor);
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                  "Java GLES signature has no native adapter"};
        }
        switch (method.result) {
        case GlesBinding::Result::none: return dx::VmValue::Void();
        case GlesBinding::Result::word: return dx::VmValue::Int(static_cast<std::int32_t>(result));
        case GlesBinding::Result::unsupported: break;
        }
        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "Java GLES return adapter is unavailable"};
    };
}

dx::IntrinsicHandler JavaGlesHandler(const Context& context, const gles::GlesApi api, std::string name,
                                     std::string descriptor) {
    auto direct = DirectGlesHandler(context, std::make_shared<const GlesBinding>(api, name, descriptor));
    // These return objects or take string arrays; their other overloads still fall through to the direct call.
    constexpr std::array<std::string_view, 14> kAdapted{"glGetString",
                                                        "glGetStringi",
                                                        "glFenceSync",
                                                        "glMapBufferRange",
                                                        "glGetProgramInfoLog",
                                                        "glGetShaderInfoLog",
                                                        "glGetShaderSource",
                                                        "glGetActiveAttrib",
                                                        "glGetActiveUniform",
                                                        "glGetTransformFeedbackVarying",
                                                        "glGetActiveUniformBlockName",
                                                        "glGetUniformIndices",
                                                        "glTransformFeedbackVaryings",
                                                        "glShaderSource"};
    if (std::ranges::find(kAdapted, name) == kAdapted.end()) return direct;
    return [context, api, name = std::move(name), descriptor = std::move(descriptor),
            direct = std::move(direct)](dx::IntrinsicContext& call) {
        if (context->session == nullptr) ModelFailure(call, "guest session is absent");
        if (name == "glGetString")
            return NativeGlesString(call, context, api, name, std::array{call.arguments[0].cat1});
        if (name == "glGetStringi")
            return NativeGlesString(call, context, api, name,
                                    std::array{call.arguments[0].cat1, call.arguments[1].cat1});
        if (name == "glFenceSync" && descriptor == "(II)J") {
            const std::array args{call.arguments[0].cat1, call.arguments[1].cat1};
            return dx::VmValue::Long(NativeGles(call, context, api, name, args));
        }
        if (name == "glMapBufferRange" && descriptor == "(IIII)Ljava/nio/Buffer;") {
            const auto length = call.arguments[2].AsInt();
            const std::array args{call.arguments[0].cat1, call.arguments[1].cat1, call.arguments[2].cat1,
                                  call.arguments[3].cat1};
            const auto address = NativeGles(call, context, api, name, args);
            if (address == 0U) return dx::VmValue::Ref(dx::VmObjectRef{});
            const auto buffer = call.vm.Buffers().NewDirect(memory::GuestAddress{address}, length);
            return dx::VmValue::Ref(buffer);
        }
        if (descriptor == "(I)Ljava/lang/String;" &&
            (name == "glGetProgramInfoLog" || name == "glGetShaderInfoLog" || name == "glGetShaderSource")) {
            const bool program = name == "glGetProgramInfoLog";
            const auto query = program ? "glGetProgramiv" : "glGetShaderiv";
            const auto parameter = name == "glGetShaderSource" ? 0x8B88U : 0x8B84U;
            return MakeString(
                call, ManagedGlObjectString(call, context, api, name, query, call.arguments[0].cat1, parameter));
        }
        if ((name == "glGetActiveAttrib" || name == "glGetActiveUniform" || name == "glGetTransformFeedbackVarying") &&
            descriptor.ends_with(")Ljava/lang/String;")) {
            const bool buffer_form = descriptor.find("Ljava/nio/IntBuffer;") != std::string::npos;
            const auto size_ref = call.arguments[2].ref;
            const auto type_ref = call.arguments[buffer_form ? 3U : 4U].ref;
            const auto size_offset = buffer_form ? 0 : call.arguments[3].AsInt();
            const auto type_offset = buffer_form ? 0 : call.arguments[5].AsInt();
            const auto max_parameter = name == "glGetActiveAttrib"    ? 0x8B8AU
                                       : name == "glGetActiveUniform" ? 0x8B87U
                                                                      : 0x8C76U;
            const auto maximum = std::max(
                1, ManagedGlQueryInt(call, context, api, "glGetProgramiv", call.arguments[0].cat1, max_parameter));
            const auto size_address = JavaIntOutputAddress(call, size_ref, size_offset);
            const auto type_address = JavaIntOutputAddress(call, type_ref, type_offset);
            std::vector<std::byte> name_bytes, name_input(static_cast<std::size_t>(maximum));
            static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
                name_input, true,
                [&](memory::GuestAddress name_address) {
                    const std::array args{call.arguments[0].cat1,
                                          call.arguments[1].cat1,
                                          static_cast<std::uint32_t>(maximum),
                                          0U,
                                          size_address.Value(),
                                          type_address.Value(),
                                          name_address.Value()};
                    return NativeGles(call, context, api, name, args);
                },
                &name_bytes));
            const auto end = std::ranges::find(name_bytes, std::byte{});
            return MakeString(call, std::string(reinterpret_cast<const char*>(name_bytes.data()),
                                                static_cast<std::size_t>(end - name_bytes.begin())));
        }
        if (name == "glGetActiveUniformBlockName" && descriptor == "(II)Ljava/lang/String;") {
            std::array<std::byte, 4> length_input{};
            std::vector<std::byte> length_output;
            static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
                length_input, true,
                [&](const memory::GuestAddress address) {
                    const std::array args{call.arguments[0].cat1, call.arguments[1].cat1, 0x8A41U, address.Value()};
                    return NativeGles(call, context, api, "glGetActiveUniformBlockiv", args);
                },
                &length_output));
            std::uint32_t maximum{};
            for (std::size_t byte = 0; byte < 4U; ++byte)
                maximum |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(length_output[byte]))
                           << (byte * 8U);
            maximum = std::max(1U, maximum);
            std::vector<std::byte> name_input(maximum), name_output;
            static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
                name_input, true,
                [&](const memory::GuestAddress address) {
                    const std::array args{call.arguments[0].cat1, call.arguments[1].cat1, maximum, 0U, address.Value()};
                    return NativeGles(call, context, api, name, args);
                },
                &name_output));
            const auto end = std::ranges::find(name_output, std::byte{});
            return MakeString(call, std::string(reinterpret_cast<const char*>(name_output.data()),
                                                static_cast<std::size_t>(end - name_output.begin())));
        }
        if (name == "glGetUniformIndices" && descriptor.starts_with("(I[Ljava/lang/String;")) {
            const auto names = call.arguments[1].ref;
            if (!names.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "uniform names are null"};
            const auto count = call.vm.Model().ArrayLength(names);
            std::vector<std::uint32_t> pointers(static_cast<std::size_t>(count));
            const auto output = call.arguments[2].ref;
            const auto offset = descriptor.ends_with("[II)V") ? call.arguments[3].AsInt() : 0;
            if (count < 0 || offset < 0 || (count != 0 && offset > INT32_MAX - (count - 1)))
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "invalid GLES uniform output range"};
            const auto output_address =
                count == 0 ? memory::GuestAddress{} : JavaIntOutputAddress(call, output, offset);
            if (count != 0) static_cast<void>(JavaIntOutputAddress(call, output, offset + count - 1));
            std::function<void(std::int32_t)> marshal_names;
            marshal_names = [&](const std::int32_t index) {
                if (index < count) {
                    const auto string = call.vm.Model().GetObjectElement(names, index);
                    if (!string.IsValid())
                        throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "uniform name is null"};
                    const auto text = call.vm.StringUtf8(string);
                    std::vector<std::byte> bytes(text.size() + 1U);
                    std::ranges::transform(text, bytes.begin(), [](const char c) { return static_cast<std::byte>(c); });
                    static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
                        bytes, false, [&](const memory::GuestAddress address) {
                            pointers[static_cast<std::size_t>(index)] = address.Value();
                            marshal_names(index + 1);
                            return 0U;
                        }));
                    return;
                }
                std::vector<std::byte> pointer_bytes(pointers.size() * 4U);
                for (std::size_t i = 0; i < pointers.size(); ++i)
                    for (std::size_t byte = 0; byte < 4U; ++byte)
                        pointer_bytes[i * 4U + byte] = static_cast<std::byte>(pointers[i] >> (byte * 8U));
                static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
                    pointer_bytes, false, [&](const memory::GuestAddress pointer_address) {
                        const std::array args{call.arguments[0].cat1, static_cast<std::uint32_t>(count),
                                              pointer_address.Value(), output_address.Value()};
                        return NativeGles(call, context, api, name, args);
                    }));
            };
            marshal_names(0);
            return dx::VmValue::Void();
        }
        if (name == "glTransformFeedbackVaryings" && descriptor == "(I[Ljava/lang/String;I)V") {
            const auto array = call.arguments[1].ref;
            if (!array.IsValid())
                throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "transform feedback varyings are null"};
            const auto count = call.vm.Model().ArrayLength(array);
            std::vector<std::uint32_t> pointers(static_cast<std::size_t>(count));
            std::function<std::uint32_t(std::int32_t)> marshal_names;
            marshal_names = [&](const std::int32_t index) -> std::uint32_t {
                if (index == count) {
                    std::vector<std::byte> bytes(pointers.size() * sizeof(std::uint32_t));
                    for (std::size_t i = 0; i < pointers.size(); ++i)
                        for (std::size_t byte = 0; byte < 4U; ++byte)
                            bytes[i * 4U + byte] = static_cast<std::byte>(pointers[i] >> (byte * 8U));
                    return context->session->GuestMemory().WithTemporaryGuestMemory(
                        bytes, false, [&](const memory::GuestAddress address) {
                            const std::array args{call.arguments[0].cat1, static_cast<std::uint32_t>(count),
                                                  address.Value(), call.arguments[2].cat1};
                            return NativeGles(call, context, api, name, args);
                        });
                }
                const auto string = call.vm.Model().GetObjectElement(array, index);
                if (!string.IsValid())
                    throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "transform feedback varying is null"};
                const auto text = call.vm.StringUtf8(string);
                std::vector<std::byte> bytes(text.size() + 1U);
                for (std::size_t i = 0; i < text.size(); ++i)
                    bytes[i] = static_cast<std::byte>(text[i]);
                return context->session->GuestMemory().WithTemporaryGuestMemory(
                    bytes, false, [&](const memory::GuestAddress address) {
                        pointers[static_cast<std::size_t>(index)] = address.Value();
                        return marshal_names(index + 1);
                    });
            };
            static_cast<void>(marshal_names(0));
            return dx::VmValue::Void();
        }
        if (name == "glShaderSource" && descriptor == "(ILjava/lang/String;)V") {
            auto text = call.vm.StringUtf8(call.arguments[1].ref);
            std::vector<std::byte> bytes;
            for (const auto character : text)
                bytes.push_back(static_cast<std::byte>(character));
            bytes.push_back(std::byte{});
            static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
                bytes, false, [&](const memory::GuestAddress source) {
                    const std::array pointer_bytes{
                        static_cast<std::byte>(source.Value()), static_cast<std::byte>(source.Value() >> 8U),
                        static_cast<std::byte>(source.Value() >> 16U), static_cast<std::byte>(source.Value() >> 24U)};
                    return context->session->GuestMemory().WithTemporaryGuestMemory(
                        pointer_bytes, false, [&](const memory::GuestAddress pointers) {
                            const std::array args{call.arguments[0].cat1, 1U, pointers.Value(), 0U};
                            return NativeGles(call, context, api, name, args);
                        });
                }));
            return dx::VmValue::Void();
        }
        return direct(call);
    };
}

[[nodiscard]] DexVmAndroidContext::BitmapState& GlBitmap(const Context& context, const dx::VmObjectRef bitmap) {
    if (!bitmap.IsValid()) {
        throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "GLUtils bitmap is null"};
    }
    const auto found = context->bitmaps.find(bitmap.Value());
    if (found == context->bitmaps.end() || found->second.recycled) {
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "GLUtils bitmap is invalid or recycled"};
    }
    return found->second;
}

dx::IntrinsicHandler GlUtilsTextureHandler(const Context& context, const bool sub_image, std::string descriptor) {
    return [context, sub_image, descriptor = std::move(descriptor)](dx::IntrinsicContext& call) {
        if (context->session == nullptr) ModelFailure(call, "guest session is absent");
        const std::size_t bitmap_index = sub_image ? 4U : (descriptor == "(IILandroid/graphics/Bitmap;I)V" ? 2U : 3U);
        const auto& bitmap = GlBitmap(context, call.arguments[bitmap_index].ref);
        constexpr std::uint32_t kRgba = 0x1908U;
        constexpr std::uint32_t kUnsignedByte = 0x1401U;
        constexpr std::uint32_t kAlpha = 0x1906U;
        constexpr std::uint32_t kRgb = 0x1907U;
        constexpr std::uint32_t kUnsignedShort565 = 0x8363U;
        constexpr std::uint32_t kUnsignedShort4444 = 0x8033U;
        constexpr std::uint32_t kUnsignedShort5551 = 0x8034U;
        constexpr std::uint32_t kLuminanceAlpha = 0x190AU;
        auto format = bitmap.config == 1 ? kAlpha : bitmap.config == 3 ? kRgb : kRgba;
        auto type = bitmap.config == 3 ? kUnsignedShort565 : bitmap.config == 4 ? kUnsignedShort4444 : kUnsignedByte;
        if (!sub_image && bitmap_index == 3U) {
            format = call.arguments[2].cat1;
            if (descriptor == "(IIILandroid/graphics/Bitmap;II)V") {
                type = call.arguments[4].cat1;
            }
        } else if (sub_image && descriptor.ends_with("Bitmap;II)V")) {
            format = call.arguments[5].cat1;
            type = call.arguments[6].cat1;
        }
        const bool compatible = ((bitmap.config == 1 || bitmap.config == 5) && type == kUnsignedByte) ||
                                ((bitmap.config == 3 || bitmap.config == 4) &&
                                 (type == kUnsignedShort4444 || type == kUnsignedShort565 ||
                                  type == kUnsignedShort5551 || (type == kUnsignedByte && format == kLuminanceAlpha)));
        if (!compatible) {
            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                  "GLUtils format/type is incompatible with Bitmap.Config"};
        }
        const auto pixels = bitmap.pixels->RawPixels();
        static_cast<void>(context->session->GuestMemory().WithTemporaryGuestMemory(
            pixels, false, [&](const memory::GuestAddress address) {
                if (sub_image) {
                    const std::array args{call.arguments[0].cat1,
                                          call.arguments[1].cat1,
                                          call.arguments[2].cat1,
                                          call.arguments[3].cat1,
                                          static_cast<std::uint32_t>(bitmap.width),
                                          static_cast<std::uint32_t>(bitmap.height),
                                          format,
                                          type,
                                          address.Value()};
                    return NativeGles(call, context, gles::GlesApi::gles2, "glTexSubImage2D", args);
                }
                const auto border = call.arguments.back().cat1;
                const std::array args{call.arguments[0].cat1,
                                      call.arguments[1].cat1,
                                      format,
                                      static_cast<std::uint32_t>(bitmap.width),
                                      static_cast<std::uint32_t>(bitmap.height),
                                      border,
                                      format,
                                      type,
                                      address.Value()};
                return NativeGles(call, context, gles::GlesApi::gles2, "glTexImage2D", args);
            }));
        return dx::VmValue::Void();
    };
}

Decl DeclareGlesClass(const Context& context, const char* class_descriptor, const char* superclass,
                      const gles::GlesApi api, const std::span<const generated_java_gles::MethodSpec> methods,
                      const std::span<const generated_java_gles::ConstantSpec> constants) {
    auto builder = dx::IntrinsicClassBuilder::Class(class_descriptor, superclass);
    builder.Constructor("()V", [](dx::IntrinsicContext&) { return dx::VmValue::Void(); });
    for (const auto& constant : constants) {
        builder.ConstantInt(constant.name, "I", constant.value);
    }
    for (const auto& method : methods) {
        builder.StaticMethod(method.name, method.descriptor,
                             JavaGlesHandler(context, api, method.name, method.descriptor));
    }
    return std::move(builder).Build();
}

}  // namespace
}  // namespace ogplay::runtime::android_intrinsics

namespace ogplay::runtime {
namespace {

constexpr std::int64_t kMillis = 1'000'000;

bool EglProducerSettled(DexVmAndroidContext& context, const DexVmAndroidContext::EglFacadeState::Producer& producer,
                        const std::optional<std::vector<dexvm::VmThreadSnapshot>>& threads) {
    if (producer.waiting || producer.blocked) return true;
    if (threads && std::ranges::any_of(*threads, [&](const auto& thread) {
            return thread.context_token == producer.context_token &&
                   (thread.status != dexvm::VmThreadStatus::running ||
                    thread.wait_state != dexvm::VmThreadWaitState::none);
        }))
        return true;
    return context.session && producer.native_thread &&
           context.session->Process().IsNativeThreadWaiting(producer.native_thread);
}

}  // namespace

void AttachEglSwapPacer(DexVmAndroidContext& context, dexvm::VmExecutionLock& execution_lock) {
    const auto driver = context.clock_driver;
    {
        std::scoped_lock lock(context.egl.pace_mutex);
        context.egl.pace_driver = driver;
        context.egl.pace_driver_blocked = false;
        context.egl.pace_shutdown = false;
        context.egl.pace_generation = 0;
    }
    AttachAndroidClockObserver(context, execution_lock);
}

void AttachAndroidClockObserver(DexVmAndroidContext& context, dexvm::VmExecutionLock& execution_lock) {
    execution_lock.SetBlockingObserver(
        &context, [](void* opaque, const std::thread::id thread, const bool blocked) noexcept {
            if (blocked) hal::ServiceThreadWindowMaintenance();
            auto& context = *static_cast<DexVmAndroidContext*>(opaque);
            if (thread == context.clock_driver && context.clock_monitors)
                context.clock_monitors->ObserveClockDriverBlocking(blocked);
            auto& egl = context.egl;
            {
                std::scoped_lock lock(egl.pace_mutex);
                if (egl.pace_driver == thread) egl.pace_driver_blocked = blocked;
                if (const auto it = egl.producers.find(thread); it != egl.producers.end()) {
                    it->second.blocked = blocked;
                    if (blocked) it->second.wait_timed_out = false;
                }
            }
            egl.pace_changed.notify_all();
        });
}

void DetachEglSwapPacer(DexVmAndroidContext& context, dexvm::VmExecutionLock& execution_lock) {
    ShutdownEglSwapPacer(context);
    AttachAndroidClockObserver(context, execution_lock);
    std::scoped_lock lock(context.egl.pace_mutex);
    context.egl.pace_driver.reset();
    context.egl.pace_driver_blocked = false;
}

bool EglProducersSettled(DexVmAndroidContext& context, bool wait) {
    auto& egl = context.egl;
    std::unique_lock lock(egl.pace_mutex);
    const auto settled = [&] {
        if (egl.pace_shutdown || egl.pace_driver_blocked || std::ranges::all_of(egl.producers, [](const auto& item) {
                return item.second.waiting || item.second.blocked;
            }))
            return true;
        // ReacquireAfterBlocking reports runnable before it competes for the VM
        // lock. The runtime wait state remains set until that acquisition ends.
        const auto threads = context.threads ? context.threads->TrySnapshot() : std::nullopt;
        bool ready = true;
        for (auto& [_, producer] : egl.producers) {
            if (EglProducerSettled(context, producer, threads))
                producer.wait_timed_out = false;
            else if (!producer.wait_timed_out)
                ready = false;
        }
        return ready;
    };
    // Native futex residency has no VM-lock transition. Poll only to recheck that
    // exact wait state and the caller's Clock deadline; no elapsed-time heuristic.
    if (!wait) return settled();
    const auto slice =
        std::chrono::milliseconds(context.frame_period_ns == 0 && context.uptime_nanos.Following() ? 3 : 1);
    return base::OffCpuWait([&] { return egl.pace_changed.wait_for(lock, slice, settled); });
}

void ReleaseOverdueEglProducers(DexVmAndroidContext& context, std::uint64_t waited_ns, base::Logger* logger) {
    auto& egl = context.egl;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> overdue;
    {
        std::scoped_lock lock(egl.pace_mutex);
        if (egl.pace_shutdown || egl.pace_driver_blocked) return;
        const auto threads = context.threads ? context.threads->TrySnapshot() : std::nullopt;
        for (auto& [_, producer] : egl.producers) {
            if (!producer.wait_timed_out && !EglProducerSettled(context, producer, threads)) {
                // One warning for this stall. Swap or blocking re-arms the producer.
                producer.wait_timed_out = true;
                overdue.emplace_back(producer.native_thread, producer.context_token);
            }
        }
    }
    if (logger)
        for (const auto& [thread, token] : overdue)
            logger->Write(base::LogLevel::warn, "runtime.egl.pacing", "EGL producer wait budget exceeded",
                          {.guest_thread = thread},
                          {{"producer_thread", thread}, {"context_token", token}, {"waited_ns", waited_ns}},
                          {.mode = base::RateLimitMode::none});
}

void AdvanceEglSwapPacer(DexVmAndroidContext& context) {
    {
        std::scoped_lock lock(context.egl.pace_mutex);
        ++context.egl.pace_generation;
        for (auto& [_, producer] : context.egl.producers)
            if (producer.waiting) producer.waiting = false;
    }
    context.egl.pace_changed.notify_all();
}

void ShutdownEglSwapPacer(DexVmAndroidContext& context) {
    {
        std::scoped_lock lock(context.egl.pace_mutex);
        context.egl.pace_shutdown = true;
    }
    context.egl.pace_changed.notify_all();
}

std::optional<EglSwapPacerSnapshot> TryEglSwapPacerSnapshot(DexVmAndroidContext& context) {
    std::unique_lock lock(context.egl.pace_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    return EglSwapPacerSnapshot{context.egl.pace_driver.has_value(), context.egl.pace_driver_blocked,
                                context.egl.pace_shutdown, context.egl.surface_retired.load(std::memory_order_acquire),
                                context.egl.pace_generation};
}

void RetireGuestEglSurface(DexVmAndroidContext& context) {
    context.egl.surface_retired.store(true, std::memory_order_release);
    ShutdownEglSwapPacer(context);
}

bool PaceEglSwap(DexVmAndroidContext& context, dexvm::VmExecutionLock& execution_lock, std::uint64_t native_thread,
                 std::uint32_t window_surface, std::uint64_t context_token) {
    auto& egl = context.egl;
    const auto thread = std::this_thread::get_id();
    std::uint64_t observed;
    std::int64_t entered;
    std::optional<std::int64_t> previous;
    {
        std::scoped_lock lock(egl.pace_mutex);
        if (const auto it = egl.producers.find(thread); it != egl.producers.end()) it->second.wait_timed_out = false;
        if (!egl.pace_driver.has_value() || *egl.pace_driver == thread || egl.pace_shutdown) {
            return false;
        }
        observed = egl.pace_generation;
        if (native_thread) {
            auto& producer = egl.producers[thread];
            producer.native_thread = native_thread;
            producer.context_token = context_token;
            producer.window_surface = window_surface;
            producer.waiting = true;
            producer.blocked = false;
        }
        auto& timing = egl.swap_timing[thread];
        entered = timing.entered_uptime_nanos = context.uptime_nanos.load();
        previous = timing.released_uptime_nanos;
    }
    egl.pace_changed.notify_all();
    const auto depth = execution_lock.ReleaseForBlocking(false);
    bool paced = true;
    try {
        std::unique_lock lock(egl.pace_mutex);
        // Never retain a map reference across a park: thread retirement may
        // erase it while the execution lock is released.
        const auto target = entered + kMillis;
        bool granted = false;
        const auto deadline =
            std::max(target, previous ? *previous + static_cast<std::int64_t>(context.frame_period_ns) : entered);
        while (!egl.pace_shutdown && egl.pace_driver.has_value()) {
            lock.unlock();
            hal::ServiceThreadWindowMaintenance();
            lock.lock();
            if (egl.pace_driver_blocked) {
                // Clock advancement can notify schedulers and take monitor locks.
                // The blocking observer takes those locks before pace_mutex.
                lock.unlock();
                const bool timed_clock =
                    context.clock_monitors && context.stall_clock && context.clock_monitors->HasTimedParkClockSource();
                if (timed_clock)
                    static_cast<void>(context.clock_monitors->TryAdvanceClockForTimedPark(
                        context_token, (deadline + kMillis - 1) / kMillis));
                lock.lock();
                if (!egl.pace_driver_blocked) continue;
                // Standalone VMs without a realtime stall source retain the
                // handshake escape. Production manual and realtime sessions have it.
                if (!timed_clock) {
                    paced = false;
                    break;
                }
                const auto now = context.uptime_nanos.load();
                if (now >= deadline) break;
                // Bounded host waits; the unified Clock alone decides release.
                base::OffCpuWait([&] {
                    return egl.pace_changed.wait_for(lock, std::chrono::nanoseconds(std::min(deadline - now, kMillis)));
                });
            } else {
                if (egl.pace_generation != observed) {
                    observed = egl.pace_generation;
                    granted = true;
                }
                if (granted) {
                    const auto reading = context.uptime_nanos.Read();
                    if (reading.following) {
                        if (!previous || reading.nanos >= *previous + kMillis) break;
                        const auto remaining = *previous + kMillis - reading.nanos;
                        base::OffCpuWait(
                            [&] { return egl.pace_changed.wait_for(lock, std::chrono::nanoseconds(remaining)); });
                    } else {
                        if (reading.nanos >= target) break;
                        // A stepped producer that missed this VSYNC settles until the next generation.
                        granted = false;
                        if (const auto it = egl.producers.find(thread); it != egl.producers.end())
                            it->second.waiting = true;
                        egl.pace_changed.notify_all();
                    }
                } else {
                    base::OffCpuWait([&] {
                        if (hal::HasThreadWindowMaintenance())
                            return egl.pace_changed.wait_for(lock, std::chrono::milliseconds(1));
                        egl.pace_changed.wait(lock);
                        return std::cv_status::no_timeout;
                    });
                }
            }
        }
        if (const auto it = egl.producers.find(thread); it != egl.producers.end()) it->second.waiting = false;
        if (const auto it = egl.swap_timing.find(thread); it != egl.swap_timing.end())
            it->second.released_uptime_nanos = context.uptime_nanos.load();
    } catch (...) {
        execution_lock.ReacquireAfterBlocking(depth, false);
        throw;
    }
    execution_lock.ReacquireAfterBlocking(depth, false);
    return paced;
}

bool PaceNativeEglSwap(DexVmAndroidContext& context, dexvm::VmExecutionLock& execution_lock,
                       std::uint32_t window_surface) {
    std::uint64_t native_thread{}, context_token{};
    {
        std::scoped_lock lock(context.egl.pace_mutex);
        const auto it = context.egl.producers.find(std::this_thread::get_id());
        if (it == context.egl.producers.end() || it->second.window_surface != window_surface) return false;
        native_thread = it->second.native_thread;
        context_token = it->second.context_token;
    }
    return PaceEglSwap(context, execution_lock, native_thread, window_surface, context_token);
}

}  // namespace ogplay::runtime

namespace ogplay::runtime::android_intrinsics {

Decl Declare_android_opengl_GLES10_Class(const Context& context) {
    return DeclareGlesClass(context, "Landroid/opengl/GLES10;", "Ljava/lang/Object;", gles::GlesApi::gles1,
                            generated_java_gles::kGLES10Methods, generated_java_gles::kGLES10Constants);
}

Decl Declare_android_opengl_GLES10Ext_Class(const Context& context) {
    return DeclareGlesClass(context, "Landroid/opengl/GLES10Ext;", "Ljava/lang/Object;",
                            gles::GlesApi::gles1_extensions, generated_java_gles::kGLES10ExtMethods,
                            generated_java_gles::kGLES10ExtConstants);
}

Decl Declare_android_opengl_GLES11_Class(const Context& context) {
    return DeclareGlesClass(context, "Landroid/opengl/GLES11;", "Landroid/opengl/GLES10;", gles::GlesApi::gles1,
                            generated_java_gles::kGLES11Methods, generated_java_gles::kGLES11Constants);
}

Decl Declare_android_opengl_GLES11Ext_Class(const Context& context) {
    return DeclareGlesClass(context, "Landroid/opengl/GLES11Ext;", "Ljava/lang/Object;",
                            gles::GlesApi::gles1_extensions, generated_java_gles::kGLES11ExtMethods,
                            generated_java_gles::kGLES11ExtConstants);
}

Decl Declare_android_opengl_GLES20_Class(const Context& context) {
    return DeclareGlesClass(context, "Landroid/opengl/GLES20;", "Ljava/lang/Object;", gles::GlesApi::gles2,
                            generated_java_gles::kGLES20Methods, generated_java_gles::kGLES20Constants);
}

Decl Declare_android_opengl_GLUtils_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/opengl/GLUtils;", "Ljava/lang/Object;");
    for (const auto& method : generated_java_gles::kGLUtilsMethods) {
        const std::string_view name = method.name;
        if (name == "getInternalFormat" || name == "getType") {
            builder.StaticMethod(method.name, method.descriptor, [context, name](dx::IntrinsicContext& call) {
                const auto& bitmap = GlBitmap(context, call.arguments[0].ref);
                if (name == "getInternalFormat") {
                    return dx::VmValue::Int(bitmap.config == 1 ? 0x1906 : bitmap.config == 3 ? 0x1907 : 0x1908);
                }
                return dx::VmValue::Int(bitmap.config == 3 ? 0x8363 : bitmap.config == 4 ? 0x8033 : 0x1401);
            });
        } else if (name == "texImage2D") {
            builder.StaticMethod(method.name, method.descriptor,
                                 GlUtilsTextureHandler(context, false, method.descriptor));
        } else if (name == "texSubImage2D") {
            builder.StaticMethod(method.name, method.descriptor,
                                 GlUtilsTextureHandler(context, true, method.descriptor));
        } else if (name == "getEGLErrorString") {
            builder.StaticMethod(method.name, method.descriptor, [](dx::IntrinsicContext& call) {
                static const std::unordered_map<std::int32_t, std::string> names{
                    {0x3000, "EGL_SUCCESS"},           {0x3001, "EGL_NOT_INITIALIZED"},
                    {0x3002, "EGL_BAD_ACCESS"},        {0x3003, "EGL_BAD_ALLOC"},
                    {0x3004, "EGL_BAD_ATTRIBUTE"},     {0x3005, "EGL_BAD_CONFIG"},
                    {0x3006, "EGL_BAD_CONTEXT"},       {0x3007, "EGL_BAD_CURRENT_SURFACE"},
                    {0x3008, "EGL_BAD_DISPLAY"},       {0x3009, "EGL_BAD_MATCH"},
                    {0x300A, "EGL_BAD_NATIVE_PIXMAP"}, {0x300B, "EGL_BAD_NATIVE_WINDOW"},
                    {0x300C, "EGL_BAD_PARAMETER"},     {0x300D, "EGL_BAD_SURFACE"},
                    {0x300E, "EGL_CONTEXT_LOST"}};
                const auto error = call.arguments[0].AsInt();
                const auto found = names.find(error);
                if (found != names.end()) return MakeString(call, found->second);
                const auto hex = "0123456789abcdef";
                std::string value{"0x"};
                for (int shift = 28; shift >= 0; shift -= 4) {
                    value.push_back(hex[(static_cast<std::uint32_t>(error) >> shift) & 0xfU]);
                }
                return MakeString(call, value);
            });
        } else {
            builder.StaticMethod(method.name, method.descriptor,
                                 JavaGlesHandler(context, gles::GlesApi::gles2, method.name, method.descriptor));
        }
    }
    return std::move(builder).Build();
}

namespace {

dx::VmValue GluString(dx::IntrinsicContext& call, const std::int32_t error) {
    const char* text = nullptr;
    switch (error) {
    case 0: text = "no error"; break;
    case 0x0500: text = "invalid enum"; break;
    case 0x0501: text = "invalid value"; break;
    case 0x0502: text = "invalid operation"; break;
    case 0x0503: text = "stack overflow"; break;
    case 0x0504: text = "stack underflow"; break;
    case 0x0505: text = "out of memory"; break;
    default: return dx::VmValue::Ref(dx::VmObjectRef{});
    }
    return MakeString(call, text);
}

void GluCall(dx::IntrinsicContext& call, const dx::VmObjectRef receiver, const std::string_view name,
             const std::string_view descriptor, std::vector<dx::VmValue> arguments) {
    if (!receiver.IsValid()) {
        throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "gl == null"};
    }
    auto& linker = call.vm.Linker();
    const auto klass = call.vm.Model().ObjectClass(receiver);
    const auto index = linker.FindVtableIndex(klass, std::string{name}, std::string{descriptor});
    if (!index.has_value()) {
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "GL10 method is unavailable"};
    }
    arguments.insert(arguments.begin(), dx::VmValue::Ref(receiver));
    const auto outcome = call.vm.Call(linker.Class(klass).vtable[*index], arguments);
    if (outcome.exception.IsValid()) {
        throw dx::VmJavaThrow{"Ljava/lang/RuntimeException;", "GL10 method failed"};
    }
}

std::array<float, 16> GluReadMatrix(dx::IntrinsicContext& call, const dx::VmObjectRef array,
                                    const std::int32_t offset) {
    if (!array.IsValid()) {
        throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "matrix == null"};
    }
    if (offset < 0 || call.vm.Model().ArrayLength(array) - offset < 16) {
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "matrix offset is outside the array"};
    }
    std::array<float, 16> result{};
    for (std::int32_t index = 0; index < 16; ++index) {
        result[static_cast<std::size_t>(index)] = std::bit_cast<float>(
            static_cast<std::uint32_t>(call.vm.Model().GetPrimitiveElement(array, offset + index)));
    }
    return result;
}

std::array<std::int32_t, 4> GluReadViewport(dx::IntrinsicContext& call, const dx::VmObjectRef array,
                                            const std::int32_t offset) {
    if (!array.IsValid()) {
        throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "viewport == null"};
    }
    if (offset < 0 || call.vm.Model().ArrayLength(array) - offset < 4) {
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "viewport offset is outside the array"};
    }
    std::array<std::int32_t, 4> result{};
    for (std::int32_t index = 0; index < 4; ++index) {
        result[static_cast<std::size_t>(index)] =
            static_cast<std::int32_t>(call.vm.Model().GetPrimitiveElement(array, offset + index));
    }
    return result;
}

std::array<float, 16> GluMultiply(const std::array<float, 16>& left, const std::array<float, 16>& right) {
    std::array<float, 16> result{};
    for (std::size_t column = 0; column < 4; ++column) {
        for (std::size_t row = 0; row < 4; ++row) {
            for (std::size_t inner = 0; inner < 4; ++inner) {
                result[column * 4U + row] += left[inner * 4U + row] * right[column * 4U + inner];
            }
        }
    }
    return result;
}

std::array<float, 4> GluMultiply(const std::array<float, 16>& matrix, const std::array<float, 4>& vector) {
    std::array<float, 4> result{};
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            result[row] += matrix[column * 4U + row] * vector[column];
        }
    }
    return result;
}

std::optional<std::array<float, 16>> GluInverse(const std::array<float, 16>& matrix) {
    std::array<std::array<double, 8>, 4> rows{};
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            rows[row][column] = matrix[column * 4U + row];
        }
        rows[row][row + 4U] = 1.0;
    }
    for (std::size_t column = 0; column < 4; ++column) {
        std::size_t pivot = column;
        for (std::size_t row = column + 1U; row < 4; ++row) {
            if (std::abs(rows[row][column]) > std::abs(rows[pivot][column])) pivot = row;
        }
        if (std::abs(rows[pivot][column]) < 1.0e-20) return std::nullopt;
        std::swap(rows[pivot], rows[column]);
        const auto divisor = rows[column][column];
        for (auto& value : rows[column])
            value /= divisor;
        for (std::size_t row = 0; row < 4; ++row) {
            if (row == column) continue;
            const auto factor = rows[row][column];
            for (std::size_t index = 0; index < 8; ++index) {
                rows[row][index] -= factor * rows[column][index];
            }
        }
    }
    std::array<float, 16> result{};
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            result[column * 4U + row] = static_cast<float>(rows[row][column + 4U]);
        }
    }
    return result;
}

void GluWriteVector(dx::IntrinsicContext& call, const dx::VmObjectRef array, const std::int32_t offset,
                    const std::span<const float> values) {
    if (!array.IsValid()) {
        throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "output == null"};
    }
    if (offset < 0 || call.vm.Model().ArrayLength(array) - offset < static_cast<std::int32_t>(values.size())) {
        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "output offset is outside the array"};
    }
    for (std::size_t index = 0; index < values.size(); ++index) {
        call.vm.Model().SetPrimitiveElement(array, offset + static_cast<std::int32_t>(index),
                                            std::bit_cast<std::uint32_t>(values[index]));
    }
}

}  // namespace

Decl Declare_android_opengl_GLU_Class(const Context& context) {
    static_cast<void>(context);
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/opengl/GLU;", "Ljava/lang/Object;");
    builder.StaticMethod("gluErrorString", "(I)Ljava/lang/String;",
                         [](dx::IntrinsicContext& call) { return GluString(call, call.arguments[0].AsInt()); });
    builder.StaticMethod("gluOrtho2D", "(Ljavax/microedition/khronos/opengles/GL10;FFFF)V",
                         [](dx::IntrinsicContext& call) {
                             GluCall(call, call.arguments[0].ref, "glOrthof", "(FFFFFF)V",
                                     {call.arguments[1], call.arguments[2], call.arguments[3], call.arguments[4],
                                      dx::VmValue::Float(-1.0F), dx::VmValue::Float(1.0F)});
                             return dx::VmValue::Void();
                         });
    builder.StaticMethod(
        "gluPerspective", "(Ljavax/microedition/khronos/opengles/GL10;FFFF)V", [](dx::IntrinsicContext& call) {
            const auto near_value = call.arguments[3].AsFloat();
            const auto top = near_value * std::tan(call.arguments[1].AsFloat() * std::numbers::pi_v<float> / 360.0F);
            const auto bottom = -top;
            const auto left = bottom * call.arguments[2].AsFloat();
            const auto right = top * call.arguments[2].AsFloat();
            GluCall(call, call.arguments[0].ref, "glFrustumf", "(FFFFFF)V",
                    {dx::VmValue::Float(left), dx::VmValue::Float(right), dx::VmValue::Float(bottom),
                     dx::VmValue::Float(top), call.arguments[3], call.arguments[4]});
            return dx::VmValue::Void();
        });
    builder.StaticMethod(
        "gluLookAt", "(Ljavax/microedition/khronos/opengles/GL10;FFFFFFFFF)V", [](dx::IntrinsicContext& call) {
            const std::array eye{call.arguments[1].AsFloat(), call.arguments[2].AsFloat(), call.arguments[3].AsFloat()};
            std::array forward{call.arguments[4].AsFloat() - eye[0], call.arguments[5].AsFloat() - eye[1],
                               call.arguments[6].AsFloat() - eye[2]};
            const std::array up{call.arguments[7].AsFloat(), call.arguments[8].AsFloat(), call.arguments[9].AsFloat()};
            const auto normalize = [](std::array<float, 3>& value) {
                const auto length = std::hypot(value[0], value[1], value[2]);
                if (length == 0.0F) return false;
                for (auto& component : value)
                    component /= length;
                return true;
            };
            if (!normalize(forward)) {
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "eye and center coincide"};
            }
            std::array side{forward[1] * up[2] - forward[2] * up[1], forward[2] * up[0] - forward[0] * up[2],
                            forward[0] * up[1] - forward[1] * up[0]};
            if (!normalize(side)) {
                throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "up vector is parallel to view"};
            }
            const std::array actual_up{side[1] * forward[2] - side[2] * forward[1],
                                       side[2] * forward[0] - side[0] * forward[2],
                                       side[0] * forward[1] - side[1] * forward[0]};
            std::array<float, 16> rotation{
                side[0], actual_up[0], -forward[0], 0.0F, side[1], actual_up[1], -forward[1], 0.0F,
                side[2], actual_up[2], -forward[2], 0.0F, 0.0F,    0.0F,         0.0F,        1.0F};
            std::array<float, 16> translation{1.0F, 0.0F, 0.0F, 0.0F, 0.0F,    1.0F,    0.0F,    0.0F,
                                              0.0F, 0.0F, 1.0F, 0.0F, -eye[0], -eye[1], -eye[2], 1.0F};
            const auto matrix = GluMultiply(rotation, translation);
            const auto array = call.vm.Model().NewPrimitiveArray(call.vm.Linker().ResolveDescriptor("[F"),
                                                                 JniPrimitiveKind::float_value, 16);
            for (std::int32_t index = 0; index < 16; ++index) {
                call.vm.Model().SetPrimitiveElement(
                    array, index, std::bit_cast<std::uint32_t>(matrix[static_cast<std::size_t>(index)]));
            }
            GluCall(call, call.arguments[0].ref, "glMultMatrixf", "([FI)V",
                    {dx::VmValue::Ref(array), dx::VmValue::Int(0)});
            return dx::VmValue::Void();
        });
    builder.StaticMethod("gluProject", "(FFF[FI[FI[II[FI)I", [](dx::IntrinsicContext& call) {
        const auto model = GluReadMatrix(call, call.arguments[3].ref, call.arguments[4].AsInt());
        const auto projection = GluReadMatrix(call, call.arguments[5].ref, call.arguments[6].AsInt());
        const auto viewport = GluReadViewport(call, call.arguments[7].ref, call.arguments[8].AsInt());
        const auto clip = GluMultiply(
            GluMultiply(projection, model),
            std::array{call.arguments[0].AsFloat(), call.arguments[1].AsFloat(), call.arguments[2].AsFloat(), 1.0F});
        if (clip[3] == 0.0F) return dx::VmValue::Int(0);
        const auto inverse_w = 1.0F / clip[3];
        const std::array output{viewport[0] + viewport[2] * (clip[0] * inverse_w + 1.0F) * 0.5F,
                                viewport[1] + viewport[3] * (clip[1] * inverse_w + 1.0F) * 0.5F,
                                (clip[2] * inverse_w + 1.0F) * 0.5F};
        GluWriteVector(call, call.arguments[9].ref, call.arguments[10].AsInt(), output);
        return dx::VmValue::Int(1);
    });
    builder.StaticMethod("gluUnProject", "(FFF[FI[FI[II[FI)I", [](dx::IntrinsicContext& call) {
        const auto model = GluReadMatrix(call, call.arguments[3].ref, call.arguments[4].AsInt());
        const auto projection = GluReadMatrix(call, call.arguments[5].ref, call.arguments[6].AsInt());
        const auto viewport = GluReadViewport(call, call.arguments[7].ref, call.arguments[8].AsInt());
        const auto inverse = GluInverse(GluMultiply(projection, model));
        if (!inverse.has_value() || viewport[2] == 0 || viewport[3] == 0) return dx::VmValue::Int(0);
        const auto output =
            GluMultiply(*inverse, std::array{2.0F * (call.arguments[0].AsFloat() - viewport[0]) / viewport[2] - 1.0F,
                                             2.0F * (call.arguments[1].AsFloat() - viewport[1]) / viewport[3] - 1.0F,
                                             2.0F * call.arguments[2].AsFloat() - 1.0F, 1.0F});
        GluWriteVector(call, call.arguments[9].ref, call.arguments[10].AsInt(), output);
        return dx::VmValue::Int(1);
    });
    // AOSP 4.4 ROM line 26.
    builder.Constructor(
        "()V",
        [](dx::IntrinsicContext& c) {
            const auto target =
                c.vm.Linker().FindDirectMethod(c.vm.Linker().ResolveDescriptor("Ljava/lang/Object;"), "<init>", "()V");
            const auto result = c.vm.Call(*target, std::vector<dx::VmValue>{dx::VmValue::Ref(c.receiver)});
            if (result.exception.IsValid())
                throw dx::VmJavaThrow{c.vm.Linker().Class(result.exception_class).descriptor, result.exception_message,
                                      result.exception};
            return result.value;
        },
        dx::kAccPublic);

    return std::move(builder).Build();
}

Decl Declare_android_opengl_GLES30_Class(const Context& context) {
    return DeclareGlesClass(context, "Landroid/opengl/GLES30;", "Landroid/opengl/GLES20;", gles::GlesApi::gles3,
                            generated_java_gles::kGLES30Methods, generated_java_gles::kGLES30Constants);
}

namespace {
using EglValue = dx::VmValue;

std::uint32_t RomEglHandle(dx::IntrinsicContext& call, std::size_t index, const char* field) {
    return WindowField(call.vm, dx::IntrinsicCall(call).NonNullRef(index, field), field, "I").bits;
}

EglValue ForwardEgl(dx::IntrinsicContext& call, const Context& context, std::string_view name,
                    std::span<const std::uint32_t> args) {
    const auto result = NativeEgl(call, context, name, args);
    if (result && (name == "eglMakeCurrent" || name == "eglReleaseThread")) {
        const auto token = call.vm.CurrentContextToken();
        const bool native_owned = context->threads && context->threads->NativeContextDaemon(token).has_value();
        const bool window = name == "eglMakeCurrent" && args.back() && context->egl.window_surfaces.contains(args[1]);
        const auto thread = window && token != 1U && !native_owned ? EglThreadId(call, context) : 0U;
        {
            std::scoped_lock lock(context->egl.pace_mutex);
            context->egl.swap_timing.erase(std::this_thread::get_id());
            if (thread) {
                auto& producer = context->egl.producers[std::this_thread::get_id()];
                producer = {false, false, thread, token, args[1]};
            } else {
                context->egl.producers.erase(std::this_thread::get_id());
            }
        }
        context->egl.pace_changed.notify_all();
    }
    if (result && name == "eglDestroySurface") {
        context->egl.window_surfaces.erase(args[1]);
        std::scoped_lock lock(context->egl.pace_mutex);
        std::erase_if(context->egl.producers, [&](const auto& item) { return item.second.window_surface == args[1]; });
        context->egl.pace_changed.notify_all();
    }
    if (name == "eglSwapBuffers" && result && context->egl.window_surfaces.contains(args[1])) {
        // Native-owned threads may call EGL through JNI while running a
        // process-lifetime loop. Keep their existing one-way pacing, but
        // do not make their loop depend on a future Clock advance.
        const bool native_owned =
            context->threads && context->threads->NativeContextDaemon(call.vm.CurrentContextToken()).has_value();
        PaceEglSwap(*context, call.vm.ExecutionLock(), native_owned ? 0U : EglThreadId(call, context), args[1],
                    call.vm.CurrentContextToken());
    }
    return EglValue::Int(static_cast<int>(result));
}

dx::IntrinsicHandler RomEglForward(const Context& context, std::string name, std::vector<const char*> fields) {
    return [context, name = std::move(name), fields = std::move(fields)](dx::IntrinsicContext& call) {
        std::vector<std::uint32_t> args;
        for (std::size_t i = 0; i < fields.size(); ++i)
            args.push_back(fields[i] ? RomEglHandle(call, i, fields[i]) : call.arguments[i].cat1);
        return ForwardEgl(call, context, name, args);
    };
}

dx::IntrinsicHandler RomEglConfigs(const Context& context, bool choose) {
    return [context, choose](dx::IntrinsicContext& call) {
        const auto display = RomEglHandle(call, 0, "mEGLDisplay");
        const auto configs = call.arguments[choose ? 2U : 1U].ref;
        const auto capacity = call.arguments[choose ? 3U : 2U].AsInt();
        const auto count = call.arguments[choose ? 4U : 3U].ref;
        if (capacity < 0 || !count.IsValid() || call.vm.Model().ArrayLength(count) < 1 ||
            (configs.IsValid() && call.vm.Model().ArrayLength(configs) < capacity)) {
            LatchEglError(call, context, kBadParameter);
            return Bool(false);
        }
        const auto length = configs.IsValid() ? static_cast<std::size_t>(capacity) : 0U;
        return WithIntArray(call, context, count, true, [&](std::uint32_t count_addr) {
            const auto execute = [&](std::uint32_t attributes) {
                std::vector<std::byte> storage(std::max<std::size_t>(length, 1U) * sizeof(std::uint32_t)), output;
                const auto result = context->session->GuestMemory().WithTemporaryGuestMemory(
                    storage, true,
                    [&](memory::GuestAddress config_addr) {
                        const auto data = configs.IsValid() ? config_addr.Value() : 0U;
                        const auto size = static_cast<std::uint32_t>(capacity);
                        return choose ? NativeEgl(call, context, "eglChooseConfig",
                                                  std::array{display, attributes, data, size, count_addr})
                                      : NativeEgl(call, context, "eglGetConfigs",
                                                  std::array{display, data, size, count_addr});
                    },
                    &output);
                if (result != 0U) {
                    for (std::size_t i = 0; i < length; ++i) {
                        std::uint32_t handle{};
                        for (std::size_t byte = 0; byte < sizeof(handle); ++byte)
                            handle |= std::to_integer<std::uint32_t>(output[i * sizeof(handle) + byte]) << (byte * 8U);
                        if (handle == 0U) break;
                        const auto wrapper = NewPlatformObject(call.vm, "Lcom/google/android/gles_jni/EGLConfigImpl;",
                                                               "(I)V", {EglValue::Int(static_cast<int>(handle))});
                        call.vm.Model().SetObjectElement(configs, static_cast<JniSize>(i), wrapper);
                    }
                }
                return Bool(result != 0U);
            };
            if (choose) return WithIntArray(call, context, call.arguments[1].ref, false, execute);
            return execute(0U);
        });
    };
}

constexpr auto kEgl14 = "Landroid/opengl/EGL14;";

struct EglType {
    const char* descriptor;
    const char* sentinel;
};

constexpr EglType kDisplay{"Landroid/opengl/EGLDisplay;", "EGL_NO_DISPLAY"};
constexpr EglType kSurface{"Landroid/opengl/EGLSurface;", "EGL_NO_SURFACE"};
constexpr EglType kContext{"Landroid/opengl/EGLContext;", "EGL_NO_CONTEXT"};

[[noreturn]] void InvalidEglArgument(std::string message) {
    throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", std::move(message)};
}

std::uint32_t Egl14Handle(dx::IntrinsicContext& c, std::size_t i) {
    const auto object = c.arguments[i].ref;
    if (!object.IsValid()) InvalidEglArgument("Object is set to null.");
    return WindowField(c.vm, object, "mHandle", "I").bits;
}

EglValue Egl14Object(dx::IntrinsicContext& c, EglType type, std::uint32_t handle) {
    if (handle)
        return EglValue::Ref(
            NewPlatformObject(c.vm, type.descriptor, "(I)V", {EglValue::Int(static_cast<int>(handle))}));
    auto& linker = c.vm.Linker();
    const auto owner = linker.ResolveDescriptor(kEgl14);
    const auto field = linker.FindFieldRecursive(owner, type.sentinel, type.descriptor);
    if (!field) ModelFailure(c, type.sentinel);
    return EglValue::Ref(dx::VmObjectRef{linker.Class(owner).static_storage[linker.Field(*field).slot]});
}

struct EglArray {
    dx::VmObjectRef array;
    JniSize offset;
    JniSize remaining;

    std::uint32_t Address(dx::IntrinsicContext& c) const {
        return c.vm.Model().PrimitiveArrayAddress(array).Add(static_cast<std::uint32_t>(offset) * 4U).Value();
    }
};

EglArray CheckEglArray(dx::IntrinsicContext& c, std::size_t i, const char* name, const char* offset_name) {
    const auto array = c.arguments[i].ref;
    if (!array.IsValid()) InvalidEglArgument(std::string(name) + " == null");
    const auto offset = c.arguments[i + 1].AsInt();
    if (offset < 0) InvalidEglArgument(std::string(offset_name) + " < 0");
    return {array, offset, c.vm.Model().ArrayLength(array) - offset};
}

EglArray EglOutput(dx::IntrinsicContext& c, std::size_t i, const char* name = "value", const char* offset = "offset") {
    const auto out = CheckEglArray(c, i, name, offset);
    if (out.remaining < 1) InvalidEglArgument(std::string("length - ") + offset + " < 1 < needed");
    return out;
}

std::uint32_t EglAttributes(dx::IntrinsicContext& c, EglArray attrs) {
    for (JniSize i = 0; i < attrs.remaining; ++i)
        if (c.vm.Model().GetPrimitiveElement(attrs.array, attrs.offset + i) == kNone) return attrs.Address(c);
    InvalidEglArgument("attrib_list must contain EGL_NONE!");
}

void RejectTextureWindow(dx::IntrinsicContext& c, const Context& context) {
    Record(c, "dexvm.egl.surface_texture_window");
    LatchEglError(c, context, kBadNativeWindow);
}

constexpr auto kInvalidSurface = "Make sure the SurfaceView or associated SurfaceHolder has a valid Surface";

std::uint32_t CreateEglWindow(dx::IntrinsicContext& c, const Context& context, std::uint32_t display,
                              std::uint32_t config, bool egl14) {
    // API 19 checks the array and offset before the window, then looks for EGL_NONE.
    std::optional<EglArray> attrs;
    if (egl14) {
        attrs = CheckEglArray(c, 3, "attrib_list", "offset");
        if (!c.arguments[2].ref.IsValid()) InvalidEglArgument(kInvalidSurface);
    }
    const auto surface = ResolveRomSurfaceWindow(c.vm, context, c.arguments[2].ref);
    if (!surface) {
        if (egl14) InvalidEglArgument(kInvalidSurface);
        LatchEglError(c, context, kBadNativeWindow);
        return 0;
    }
    const auto array = c.arguments[3].ref;
    const auto address =
        attrs ? EglAttributes(c, *attrs) : (array.IsValid() ? c.vm.Model().PrimitiveArrayAddress(array).Value() : 0U);
    context->session->Process().UpdateSurfaceWindow(*surface);
    const auto handle = NativeEgl(c, context, "eglCreateWindowSurface",
                                  std::array{display, config, surface->identity.Value(), address});
    if (handle) context->egl.window_surfaces.insert(handle);
    return handle;
}

dx::IntrinsicHandler Egl14Configs(const Context& context, bool choose) {
    return [context, choose](dx::IntrinsicContext& c) {
        const auto display = Egl14Handle(c, 0);
        const auto attrs = choose ? EglAttributes(c, CheckEglArray(c, 1, "attrib_list", "attrib_listOffset")) : 0U;
        const auto index = choose ? 3U : 1U;
        const auto configs = CheckEglArray(c, index, "configs", "configsOffset");
        const auto size = c.arguments[index + 2].AsInt();
        if (configs.remaining < std::max(size, 0)) InvalidEglArgument("length - configsOffset < config_size < needed");
        const auto count = EglOutput(c, index + 3, "num_config", "num_configOffset");
        const auto count_addr = count.Address(c);
        std::vector<std::byte> storage(static_cast<std::size_t>(std::max(size, 1)) * sizeof(std::uint32_t)), output;
        const auto result = context->session->GuestMemory().WithTemporaryGuestMemory(
            storage, true,
            [&](memory::GuestAddress address) {
                const auto data = address.Value();
                const auto capacity = static_cast<std::uint32_t>(size);
                return choose ? NativeEgl(c, context, "eglChooseConfig",
                                          std::array{display, attrs, data, capacity, count_addr})
                              : NativeEgl(c, context, "eglGetConfigs", std::array{display, data, capacity, count_addr});
            },
            &output);
        if (!result) return Bool(false);
        const auto written = static_cast<JniSize>(c.vm.Model().GetPrimitiveElement(count.array, count.offset));
        for (JniSize i = 0; i < std::min(size, written); ++i) {
            std::uint32_t handle{};
            for (std::size_t byte = 0; byte < sizeof(handle); ++byte)
                handle |= std::to_integer<std::uint32_t>(output[static_cast<std::size_t>(i) * sizeof(handle) + byte])
                          << (byte * 8U);
            const auto wrapper = NewPlatformObject(c.vm, "Landroid/opengl/EGLConfig;", "(I)V",
                                                   {EglValue::Int(static_cast<int>(handle))});
            const auto root = c.vm.ProtectReferences(std::array{wrapper});
            c.vm.Model().SetObjectElement(configs.array, configs.offset + i, wrapper);
        }
        return Bool(true);
    };
}

dx::IntrinsicHandler Egl14Query(const Context& context, const char* name) {
    return [context, name](dx::IntrinsicContext& c) {
        const auto display = Egl14Handle(c, 0);
        const auto resource = Egl14Handle(c, 1);
        const auto value = EglOutput(c, 3);
        return Bool(NativeEgl(c, context, name, std::array{display, resource, c.arguments[2].cat1, value.Address(c)}) !=
                    0U);
    };
}

dx::IntrinsicHandler Egl14Forward(const Context& context, const char* name, std::size_t handles) {
    return [context, name, handles](dx::IntrinsicContext& c) {
        std::array<std::uint32_t, 4> args{};
        for (std::size_t i = 0; i < c.arguments.size(); ++i)
            args[i] = i < handles ? Egl14Handle(c, i) : c.arguments[i].cat1;
        return ForwardEgl(c, context, name, std::span(args).first(c.arguments.size()));
    };
}
}  // namespace

Decl Declare_android_opengl_EGL14_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/opengl/EGL14;");
    builder.MergesBootClass();
    constexpr auto kPublicNative = dx::kAccPublic | dx::kAccStatic | dx::kAccNative;
    constexpr auto kPrivateNative = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;
    builder.StaticMethod(
        "_nativeClassInit", "()V",
        [](dx::IntrinsicContext& c) {
            for (const auto type : {kContext, kDisplay, kSurface}) {
                const auto object = NewPlatformObject(c.vm, type.descriptor, "(I)V", {EglValue::Int(0)});
                const auto root = c.vm.ProtectReferences(std::array{object});
                c.vm.SetIntrinsicStaticRef(kEgl14, type.sentinel, type.descriptor, object);
            }
            return EglValue::Void();
        },
        kPrivateNative);
    builder.StaticMethod("eglGetError", "()I", Egl14Forward(context, "eglGetError", 0), kPublicNative);
    builder.StaticMethod(
        "eglGetDisplay", "(I)Landroid/opengl/EGLDisplay;",
        [context](dx::IntrinsicContext& c) {
            return Egl14Object(c, kDisplay, NativeEgl(c, context, "eglGetDisplay", std::array{c.arguments[0].cat1}));
        },
        kPublicNative);
    builder.StaticMethod(
        "eglInitialize", "(Landroid/opengl/EGLDisplay;[II[II)Z",
        [context](dx::IntrinsicContext& c) {
            const auto display = Egl14Handle(c, 0);
            const auto major = EglOutput(c, 1, "major", "majorOffset");
            const auto minor = EglOutput(c, 3, "minor", "minorOffset");
            return Bool(
                NativeEgl(c, context, "eglInitialize", std::array{display, major.Address(c), minor.Address(c)}) != 0U);
        },
        kPublicNative);
    builder.StaticMethod("eglTerminate", "(Landroid/opengl/EGLDisplay;)Z", Egl14Forward(context, "eglTerminate", 1),
                         kPublicNative);
    builder.StaticMethod(
        "eglQueryString", "(Landroid/opengl/EGLDisplay;I)Ljava/lang/String;",
        [context](dx::IntrinsicContext& c) {
            const auto param = c.arguments[1].cat1;
            if (!NativeEgl(c, context, "eglQueryString", std::array{Egl14Handle(c, 0), param}))
                return EglValue::Ref(dx::VmObjectRef{});
            return MakeString(c, context->session->ManagedEglString(param));
        },
        kPublicNative);
    builder.StaticMethod("eglGetConfigs", "(Landroid/opengl/EGLDisplay;[Landroid/opengl/EGLConfig;II[II)Z",
                         Egl14Configs(context, false), kPublicNative);
    builder.StaticMethod("eglChooseConfig", "(Landroid/opengl/EGLDisplay;[II[Landroid/opengl/EGLConfig;II[II)Z",
                         Egl14Configs(context, true), kPublicNative);
    builder.StaticMethod("eglGetConfigAttrib", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;I[II)Z",
                         Egl14Query(context, "eglGetConfigAttrib"), kPublicNative);
    builder.StaticMethod(
        "_eglCreateWindowSurface",
        "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Ljava/lang/Object;[II)Landroid/opengl/EGLSurface;",
        [context](dx::IntrinsicContext& c) {
            const auto display = Egl14Handle(c, 0);
            const auto config = Egl14Handle(c, 1);
            return Egl14Object(c, kSurface, CreateEglWindow(c, context, display, config, true));
        },
        kPrivateNative);
    builder.StaticMethod(
        "_eglCreateWindowSurfaceTexture",
        "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Ljava/lang/Object;[II)Landroid/opengl/EGLSurface;",
        [context](dx::IntrinsicContext& c) {
            static_cast<void>(Egl14Handle(c, 0));
            static_cast<void>(Egl14Handle(c, 1));
            const auto attrs = CheckEglArray(c, 3, "attrib_list", "offset");
            if (!c.arguments[2].ref.IsValid()) InvalidEglArgument(kInvalidSurface);
            static_cast<void>(EglAttributes(c, attrs));
            RejectTextureWindow(c, context);
            return Egl14Object(c, kSurface, 0);
        },
        kPrivateNative);
    builder.StaticMethod(
        "eglCreatePbufferSurface",
        "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;[II)Landroid/opengl/EGLSurface;",
        [context](dx::IntrinsicContext& c) {
            const std::array args{Egl14Handle(c, 0), Egl14Handle(c, 1),
                                  EglAttributes(c, CheckEglArray(c, 2, "attrib_list", "offset"))};
            return Egl14Object(c, kSurface, NativeEgl(c, context, "eglCreatePbufferSurface", args));
        },
        kPublicNative);
    builder.StaticMethod(
        "eglCreatePixmapSurface",
        "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;I[II)Landroid/opengl/EGLSurface;",
        [](dx::IntrinsicContext&) -> EglValue {
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "eglCreatePixmapSurface"};
        },
        kPublicNative);
    builder.StaticMethod("eglDestroySurface", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;)Z",
                         Egl14Forward(context, "eglDestroySurface", 2), kPublicNative);
    builder.StaticMethod("eglQuerySurface", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I[II)Z",
                         Egl14Query(context, "eglQuerySurface"), kPublicNative);
    builder.StaticMethod("eglBindAPI", "(I)Z", Egl14Forward(context, "eglBindAPI", 0), kPublicNative);
    builder.StaticMethod("eglQueryAPI", "()I", Egl14Forward(context, "eglQueryAPI", 0), kPublicNative);
    builder.StaticMethod("eglWaitClient", "()Z", Egl14Forward(context, "eglWaitClient", 0), kPublicNative);
    builder.StaticMethod("eglReleaseThread", "()Z", Egl14Forward(context, "eglReleaseThread", 0), kPublicNative);
    builder.StaticMethod(
        "eglCreatePbufferFromClientBuffer",
        "(Landroid/opengl/EGLDisplay;IILandroid/opengl/EGLConfig;[II)Landroid/opengl/EGLSurface;",
        [context](dx::IntrinsicContext& c) {
            const std::array args{Egl14Handle(c, 0), c.arguments[1].cat1, c.arguments[2].cat1, Egl14Handle(c, 3),
                                  EglAttributes(c, CheckEglArray(c, 4, "attrib_list", "offset"))};
            return Egl14Object(c, kSurface, NativeEgl(c, context, "eglCreatePbufferFromClientBuffer", args));
        },
        kPublicNative);
    builder.StaticMethod("eglSurfaceAttrib", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;II)Z",
                         Egl14Forward(context, "eglSurfaceAttrib", 2), kPublicNative);
    builder.StaticMethod("eglBindTexImage", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I)Z",
                         Egl14Forward(context, "eglBindTexImage", 2), kPublicNative);
    builder.StaticMethod("eglReleaseTexImage", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I)Z",
                         Egl14Forward(context, "eglReleaseTexImage", 2), kPublicNative);
    builder.StaticMethod("eglSwapInterval", "(Landroid/opengl/EGLDisplay;I)Z",
                         Egl14Forward(context, "eglSwapInterval", 1), kPublicNative);
    builder.StaticMethod(
        "eglCreateContext",
        "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Landroid/opengl/EGLContext;[II)Landroid/opengl/EGLContext;",
        [context](dx::IntrinsicContext& c) {
            const std::array args{Egl14Handle(c, 0), Egl14Handle(c, 1), Egl14Handle(c, 2),
                                  EglAttributes(c, CheckEglArray(c, 3, "attrib_list", "offset"))};
            return Egl14Object(c, kContext, NativeEgl(c, context, "eglCreateContext", args));
        },
        kPublicNative);
    builder.StaticMethod("eglDestroyContext", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLContext;)Z",
                         Egl14Forward(context, "eglDestroyContext", 2), kPublicNative);
    builder.StaticMethod(
        "eglMakeCurrent",
        "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;Landroid/opengl/EGLSurface;Landroid/opengl/EGLContext;)Z",
        Egl14Forward(context, "eglMakeCurrent", 4), kPublicNative);
    builder.StaticMethod(
        "eglGetCurrentContext", "()Landroid/opengl/EGLContext;",
        [context](dx::IntrinsicContext& c) {
            return Egl14Object(c, kContext, NativeEgl(c, context, "eglGetCurrentContext", {}));
        },
        kPublicNative);
    builder.StaticMethod(
        "eglGetCurrentSurface", "(I)Landroid/opengl/EGLSurface;",
        [context](dx::IntrinsicContext& c) {
            return Egl14Object(c, kSurface,
                               NativeEgl(c, context, "eglGetCurrentSurface", std::array{c.arguments[0].cat1}));
        },
        kPublicNative);
    builder.StaticMethod(
        "eglGetCurrentDisplay", "()Landroid/opengl/EGLDisplay;",
        [context](dx::IntrinsicContext& c) {
            return Egl14Object(c, kDisplay, NativeEgl(c, context, "eglGetCurrentDisplay", {}));
        },
        kPublicNative);
    builder.StaticMethod("eglQueryContext", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLContext;I[II)Z",
                         Egl14Query(context, "eglQueryContext"), kPublicNative);
    builder.StaticMethod("eglWaitGL", "()Z", Egl14Forward(context, "eglWaitGL", 0), kPublicNative);
    builder.StaticMethod("eglWaitNative", "(I)Z", Egl14Forward(context, "eglWaitNative", 0), kPublicNative);
    builder.StaticMethod("eglSwapBuffers", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;)Z",
                         Egl14Forward(context, "eglSwapBuffers", 2), kPublicNative);
    builder.StaticMethod(
        "eglCopyBuffers", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;I)Z",
        [](dx::IntrinsicContext&) -> EglValue {
            throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;", "eglCopyBuffers"};
        },
        kPublicNative);
    return std::move(builder).Build();
}

Decl Declare_android_opengl_EGLExt_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/opengl/EGLExt;");
    builder.MergesBootClass();
    constexpr auto kPublicNative = dx::kAccPublic | dx::kAccStatic | dx::kAccNative;
    constexpr auto kPrivateNative = dx::kAccPrivate | dx::kAccStatic | dx::kAccNative;
    builder.StaticMethod(
        "_nativeClassInit", "()V", [](dx::IntrinsicContext&) { return EglValue::Void(); }, kPrivateNative);
    builder.StaticMethod(
        "eglPresentationTimeANDROID", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLSurface;J)Z",
        [context](dx::IntrinsicContext& c) {
            const auto time = c.arguments[2].wide;
            return Bool(NativeEgl(c, context, "eglPresentationTimeANDROID",
                                  std::array{Egl14Handle(c, 0), Egl14Handle(c, 1), static_cast<std::uint32_t>(time),
                                             static_cast<std::uint32_t>(time >> 32U)}) != 0U);
        },
        kPublicNative);
    return std::move(builder).Build();
}

Decl Declare_com_google_android_gles_jni_EGLImpl_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lcom/google/android/gles_jni/EGLImpl;");
    builder.MergesBootClass();
    constexpr auto kPublicNative = dx::kAccPublic | dx::kAccNative;
    constexpr auto kPrivateNative = dx::kAccPrivate | dx::kAccNative;
    constexpr auto dpy = "mEGLDisplay";
    constexpr auto cfg = "mEGLConfig";
    constexpr auto ctx = "mEGLContext";
    constexpr auto surf = "mEGLSurface";
    builder.StaticMethod(
        "_nativeClassInit", "()V", [](dx::IntrinsicContext&) { return EglValue::Void(); },
        dx::kAccPrivate | dx::kAccStatic | dx::kAccNative);

    builder.DirectMethod(
        "_eglGetDisplay", "(Ljava/lang/Object;)I",
        [context](dx::IntrinsicContext& c) {
            if (c.arguments[0].ref.IsValid()) {
                LatchEglError(c, context, kBadParameter);
                return EglValue::Int(0);
            }
            return EglValue::Int(static_cast<int>(NativeEgl(c, context, "eglGetDisplay", std::array{0U})));
        },
        kPrivateNative);
    for (const auto& [name, signature, native] :
         std::array{std::tuple{"_eglGetCurrentDisplay", "()I", "eglGetCurrentDisplay"},
                    std::tuple{"_eglGetCurrentContext", "()I", "eglGetCurrentContext"},
                    std::tuple{"_eglGetCurrentSurface", "(I)I", "eglGetCurrentSurface"}}) {
        builder.DirectMethod(
            name, signature,
            RomEglForward(context, native,
                          signature[1] == 'I' ? std::vector<const char*>{nullptr} : std::vector<const char*>{}),
            kPrivateNative);
    }
    builder.VirtualMethod(
        "eglInitialize", "(Ljavax/microedition/khronos/egl/EGLDisplay;[I)Z",
        [context](dx::IntrinsicContext& c) {
            const auto display = RomEglHandle(c, 0, dpy);
            const auto out = c.arguments[1].ref;
            if (out.IsValid() && c.vm.Model().ArrayLength(out) < 2) {
                LatchEglError(c, context, kBadParameter);
                return Bool(false);
            }
            return WithIntArray(c, context, out, true, [&](std::uint32_t address) {
                const auto result =
                    NativeEgl(c, context, "eglInitialize", std::array{display, address, address ? address + 4 : 0U});
                return Bool(result != 0U);
            });
        },
        kPublicNative);
    builder.VirtualMethod(
        "eglChooseConfig",
        "(Ljavax/microedition/khronos/egl/EGLDisplay;[I[Ljavax/microedition/khronos/egl/EGLConfig;I[I)Z",
        RomEglConfigs(context, true), kPublicNative);
    builder.VirtualMethod(
        "eglGetConfigs", "(Ljavax/microedition/khronos/egl/EGLDisplay;[Ljavax/microedition/khronos/egl/EGLConfig;I[I)Z",
        RomEglConfigs(context, false), kPublicNative);

    builder.DirectMethod(
        "_eglCreateContext",
        "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLConfig;Ljavax/microedition/khronos/egl/EGLContext;[I)I",
        [context](dx::IntrinsicContext& c) {
            const auto display = RomEglHandle(c, 0, dpy);
            const auto config = RomEglHandle(c, 1, cfg);
            const auto share = RomEglHandle(c, 2, ctx);
            return WithIntArray(c, context, c.arguments[3].ref, false, [&](std::uint32_t address) {
                return EglValue::Int(static_cast<int>(
                    NativeEgl(c, context, "eglCreateContext", std::array{display, config, share, address})));
            });
        },
        kPrivateNative);
    builder.DirectMethod(
        "_eglCreatePbufferSurface",
        "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLConfig;[I)I",
        [context](dx::IntrinsicContext& c) {
            const auto display = RomEglHandle(c, 0, dpy);
            const auto config = RomEglHandle(c, 1, cfg);
            return WithIntArray(c, context, c.arguments[2].ref, false, [&](std::uint32_t address) {
                return EglValue::Int(static_cast<int>(
                    NativeEgl(c, context, "eglCreatePbufferSurface", std::array{display, config, address})));
            });
        },
        kPrivateNative);
    builder.DirectMethod(
        "_eglCreateWindowSurface",
        "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLConfig;Ljava/lang/Object;[I)I",
        [context](dx::IntrinsicContext& c) {
            const auto display = RomEglHandle(c, 0, dpy);
            const auto config = RomEglHandle(c, 1, cfg);
            return EglValue::Int(static_cast<int>(CreateEglWindow(c, context, display, config, false)));
        },
        kPrivateNative);
    builder.DirectMethod(
        "_eglCreateWindowSurfaceTexture",
        "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLConfig;Ljava/lang/Object;[I)I",
        [context](dx::IntrinsicContext& c) {
            RejectTextureWindow(c, context);
            return EglValue::Int(0);
        },
        kPrivateNative);

    const auto query = [&](const char* name, const char* sig, const char* target) {
        builder.VirtualMethod(
            name, sig,
            [context, name, target](dx::IntrinsicContext& c) {
                const auto display = RomEglHandle(c, 0, dpy);
                const auto resource = RomEglHandle(c, 1, target);
                const auto output = c.arguments[3].ref;
                if (!output.IsValid() || c.vm.Model().ArrayLength(output) < 1) {
                    LatchEglError(c, context, kBadParameter);
                    return Bool(false);
                }
                return WithIntArray(c, context, output, true, [&](std::uint32_t address) {
                    return Bool(
                        NativeEgl(c, context, name, std::array{display, resource, c.arguments[2].cat1, address}) != 0U);
                });
            },
            kPublicNative);
    };
    query("eglGetConfigAttrib",
          "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLConfig;I[I)Z", cfg);
    query("eglQuerySurface",
          "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLSurface;I[I)Z", surf);
    query("eglQueryContext",
          "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLContext;I[I)Z", ctx);
    builder.VirtualMethod(
        "eglQueryString", "(Ljavax/microedition/khronos/egl/EGLDisplay;I)Ljava/lang/String;",
        [context](dx::IntrinsicContext& c) {
            const auto param = c.arguments[1].cat1;
            if (NativeEgl(c, context, "eglQueryString", std::array{RomEglHandle(c, 0, dpy), param}) == 0U)
                return EglValue::Ref(dx::VmObjectRef{});
            return MakeString(c, context->session->ManagedEglString(param));
        },
        kPublicNative);
    builder.VirtualMethod(
        "eglMakeCurrent",
        "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLSurface;Ljavax/microedition/khronos/egl/EGLSurface;Ljavax/microedition/khronos/egl/EGLContext;)Z",
        RomEglForward(context, "eglMakeCurrent", {dpy, surf, surf, ctx}), kPublicNative);
    builder.VirtualMethod("eglDestroyContext",
                          "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLContext;)Z",
                          RomEglForward(context, "eglDestroyContext", {dpy, ctx}), kPublicNative);
    builder.VirtualMethod("eglDestroySurface",
                          "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLSurface;)Z",
                          RomEglForward(context, "eglDestroySurface", {dpy, surf}), kPublicNative);
    builder.VirtualMethod("eglSwapBuffers",
                          "(Ljavax/microedition/khronos/egl/EGLDisplay;Ljavax/microedition/khronos/egl/EGLSurface;)Z",
                          RomEglForward(context, "eglSwapBuffers", {dpy, surf}), kPublicNative);
    builder.VirtualMethod("eglTerminate", "(Ljavax/microedition/khronos/egl/EGLDisplay;)Z",
                          RomEglForward(context, "eglTerminate", {dpy}), kPublicNative);
    builder.VirtualMethod("eglGetError", "()I", RomEglForward(context, "eglGetError", {}), kPublicNative);
    builder.VirtualMethod("eglReleaseThread", "()Z", RomEglForward(context, "eglReleaseThread", {}), kPublicNative);
    builder.VirtualMethod("eglWaitGL", "()Z", RomEglForward(context, "eglWaitGL", {}), kPublicNative);
    builder.VirtualMethod("eglWaitNative", "(ILjava/lang/Object;)Z", RomEglForward(context, "eglWaitNative", {nullptr}),
                          kPublicNative);
    return std::move(builder).Build();
}

Decl Declare_com_google_android_gles_jni_GLImpl_Natives(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lcom/google/android/gles_jni/GLImpl;");
    builder.MergesBootClass();
    for (const auto& method : generated_java_gles::kGLImplNativeMethods) {
        dx::IntrinsicHandler handler;
        std::string name = method.name;
        std::string descriptor = method.descriptor;
        if (name == "_nativeClassInit") {
            // The original initializer caches JNI IDs. Host adapters use the
            // linker/NIO APIs directly and need no process-global JNI cache.
            handler = [](dx::IntrinsicContext&) { return dx::VmValue::Void(); };
        } else {
            if (name == "_glGetString") name = "glGetString";
            const bool bounds = name.ends_with("Bounds");
            if (bounds) {
                name.resize(name.size() - 6U);
                descriptor.erase(descriptor.size() - 3U, 1U);
            }
            const auto api = gles::FindGlesFunction(gles::GlesApi::gles1, name).has_value()
                                 ? gles::GlesApi::gles1
                                 : gles::GlesApi::gles1_extensions;
            auto bridge = JavaGlesHandler(context, api, name, descriptor);
            const bool client_pointer = name.ends_with("Pointer") || name.ends_with("PointerOES");
            handler = [context, bridge = std::move(bridge), bounds, client_pointer,
                       descriptor = std::move(descriptor)](dx::IntrinsicContext& call) {
                if (client_pointer && descriptor.find("Ljava/nio/Buffer;") != std::string::npos) {
                    const auto pointer = call.arguments[call.arguments.size() - (bounds ? 2U : 1U)].ref;
                    if (!pointer.IsValid()) throw dx::VmJavaThrow{"Ljava/lang/NullPointerException;", "pointer"};
                    const auto snapshot = call.vm.Buffers().Read(pointer);
                    if (!snapshot.direct) {
                        if (context->target_sdk_version > 3U)
                            throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                                  "pointer must be a direct Buffer"};
                        Record(call, "dexvm.gl_client_array.indirect_buffer");
                        throw dx::VmJavaThrow{"Ljava/lang/UnsupportedOperationException;",
                                              "persistent indirect GL buffers are not supported"};
                    }
                    if (bounds && call.arguments.back().AsInt() != snapshot.limit - snapshot.position)
                        throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;",
                                              "pointer remaining count mismatch"};
                }
                dx::IntrinsicContext adapted{
                    call.vm, call.receiver, bounds ? call.arguments.first(call.arguments.size() - 1U) : call.arguments};
                return bridge(adapted);
            };
        }
        const auto flags = dx::kAccNative | (method.is_private ? dx::kAccPrivate : dx::kAccPublic);
        if (method.is_static)
            builder.StaticMethod(method.name, method.descriptor, std::move(handler), flags);
        else if (method.is_private)
            builder.DirectMethod(method.name, method.descriptor, std::move(handler), flags);
        else
            builder.VirtualMethod(method.name, method.descriptor, std::move(handler), flags);
    }
    return std::move(builder).Build();
}

}  // namespace ogplay::runtime::android_intrinsics
