#include "catalog.h"
#include "shared.h"
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

#include "ogplay/base/text.h"
#include "ogplay/runtime/dexvm/intrinsic_builder.h"
#include "ogplay/runtime/dexvm/interpreter.h"
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/dexvm/guest_memory.h"

namespace ogplay::runtime::dexvm::intrinsics {
namespace {

VmObjectRef FileChannelDescriptor(IntrinsicContext& c, VmObjectRef channel) {
    const auto field =
        c.vm.Linker().FindFieldRecursive(c.vm.Model().ObjectClass(channel), "fd", "Ljava/io/FileDescriptor;");
    if (!field) throw DexVmError{DexVmErrorReason::internal_invariant, "FileChannelImpl.fd is unavailable"};
    return VmObjectRef(c.vm.Model().InstanceSlots(channel)[c.vm.Linker().Field(*field).slot].bits);
}

IntrinsicClassDecl Declare_java_nio_FileChannelImpl_Overrides() {
    auto b = IntrinsicClassBuilder::Class("Ljava/nio/FileChannelImpl;");
    b.MergesBootClass();
    b.VirtualMethod(
        "transferTo", "(JJLjava/nio/channels/WritableByteChannel;)J",
        [](IntrinsicContext& c) {
            const auto position = c.arguments[0].AsLong();
            const auto count = c.arguments[1].AsLong();
            if (position < 0 || count < 0)
                throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "negative transfer range"};
            if (!c.arguments[2].ref.IsValid()) throw VmJavaThrow{"Ljava/lang/NullPointerException;", "target == null"};
            try {
                return VmValue::Long(static_cast<std::int64_t>(c.vm.IO().TransferFile(
                    FileChannelDescriptor(c, c.receiver), static_cast<std::uint64_t>(position),
                    static_cast<std::uint64_t>(count), FileChannelDescriptor(c, c.arguments[2].ref))));
            } catch (const IoRuntimeError& error) {
                throw VmJavaThrow{"Ljava/io/IOException;", error.what()};
            }
        },
        kAccPublic);
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_java_nio_charset_Charsets_Natives() {
    auto builder = IntrinsicClassBuilder::Class("Ljava/nio/charset/Charsets;");
    builder.MergesBootClass();
    const auto bounds = [](JavaObjectModel& model, VmObjectRef array, JniSize offset, JniSize length) {
        if (!array.IsValid()) throw VmJavaThrow{"Ljava/lang/NullPointerException;", "array == null"};
        if (offset < 0 || length < 0 || offset > model.ArrayLength(array) - length)
            throw VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "charset array range"};
    };
    // API19 libcore native java_nio_charset_Charsets.cpp. ASCII decoding
    // substitutes U+FFFD, while single-byte encoders substitute per code unit.
    for (const bool ascii : {false, true}) {
        builder.StaticMethod(
            ascii ? "asciiBytesToChars" : "isoLatin1BytesToChars", "([BII[C)V",
            [bounds, ascii](IntrinsicContext& c) {
                auto& model = c.vm.Model();
                const auto source = c.arguments[0].ref;
                const auto offset = c.arguments[1].AsInt();
                const auto length = c.arguments[2].AsInt();
                const auto target = c.arguments[3].ref;
                bounds(model, source, offset, length);
                bounds(model, target, 0, length);
                for (JniSize i = 0; i < length; ++i) {
                    const auto unit = model.GetPrimitiveElement(source, offset + i);
                    model.SetPrimitiveElement(target, i, ascii && unit > 0x7fU ? 0xfffdU : unit);
                }
                return VmValue::Void();
            },
            kAccPublic | kAccNative);
    }
    for (const auto& [name, encoding] :
         {std::pair{"toAsciiBytes", "US-ASCII"}, std::pair{"toIsoLatin1Bytes", "ISO-8859-1"},
          std::pair{"toUtf8Bytes", "UTF-8"}}) {
        builder.StaticMethod(
            name, "([CII)[B",
            [bounds, encoding](IntrinsicContext& c) {
                auto& model = c.vm.Model();
                const auto source = c.arguments[0].ref;
                const auto offset = c.arguments[1].AsInt();
                const auto length = c.arguments[2].AsInt();
                bounds(model, source, offset, length);
                const auto chars = model.CharArrayChars(source).substr(static_cast<std::size_t>(offset),
                                                                       static_cast<std::size_t>(length));
                const auto bytes = EncodeCharset(chars, encoding);
                if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<JniSize>::max()))
                    throw VmJavaThrow{"Ljava/lang/OutOfMemoryError;", ""};
                const auto target = model.NewPrimitiveArray(c.vm.Linker().ResolveDescriptor("[B"),
                                                            JniPrimitiveKind::byte, static_cast<JniSize>(bytes.size()));
                model.WriteByteRegion(target, 0, bytes);
                return VmValue::Ref(target);
            },
            kAccPublic | kAccNative);
    }
    return std::move(builder).Build();
}

}  // namespace

std::string CanonicalCharset(std::string name) {
    const auto original = name;
    if (name.empty()) throw VmJavaThrow{"Ljava/nio/charset/IllegalCharsetNameException;", name};
    for (std::size_t i = 0; i < name.size(); ++i) {
        auto& c = name[i];
        const bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum && (i == 0 || (c != '-' && c != '+' && c != ':' && c != '_' && c != '.')))
            throw VmJavaThrow{"Ljava/nio/charset/IllegalCharsetNameException;", original};
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    if (name == "UTF8" || name == "UTF-8") return "UTF-8";
    if (name == "UTF16" || name == "UTF-16") return "UTF-16";
    if (name == "UTF16BE" || name == "UTF-16BE") return "UTF-16BE";
    if (name == "UTF16LE" || name == "UTF-16LE") return "UTF-16LE";
    if (name == "ASCII" || name == "US-ASCII" || name == "ISO646-US") return "US-ASCII";
    if (name == "ISO-8859-1" || name == "ISO_8859-1" || name == "ISO8859_1" || name == "LATIN1") return "ISO-8859-1";
    throw VmJavaThrow{"Ljava/nio/charset/UnsupportedCharsetException;", original};
}

std::string CharsetName(Interpreter& vm, VmObjectRef charset) {
    return CanonicalCharset(vm.StringUtf8(detail::InvokeGuest(vm, charset, "name", "()Ljava/lang/String;").ref));
}

std::u16string DecodeCharset(std::span<const std::byte> bytes, const std::string& charset) {
    if (charset == "UTF-8") return detail::Utf8DecodeReplace(bytes);
    std::u16string result;
    if (charset == "US-ASCII" || charset == "ISO-8859-1") {
        result.reserve(bytes.size());
        for (const auto byte : bytes) {
            const auto value = static_cast<std::uint8_t>(byte);
            result.push_back(charset == "US-ASCII" && value > 0x7fU ? u'\ufffd' : static_cast<char16_t>(value));
        }
        return result;
    }
    bool big = charset != "UTF-16LE";
    std::size_t offset{};
    if (charset == "UTF-16" && bytes.size() >= 2U) {
        const auto first = static_cast<std::uint8_t>(bytes[0]);
        const auto second = static_cast<std::uint8_t>(bytes[1]);
        if (first == 0xffU && second == 0xfeU) {
            big = false;
            offset = 2;
        } else if (first == 0xfeU && second == 0xffU) {
            big = true;
            offset = 2;
        }
    }
    for (; offset + 1U < bytes.size(); offset += 2U) {
        const auto a = static_cast<std::uint8_t>(bytes[offset]);
        const auto b = static_cast<std::uint8_t>(bytes[offset + 1U]);
        result.push_back(static_cast<char16_t>(big ? (a << 8U) | b : (b << 8U) | a));
    }
    if (offset != bytes.size()) result.push_back(u'\ufffd');
    return result;
}

std::vector<std::byte> EncodeCharset(std::u16string_view text, const std::string& charset) {
    if (charset == "UTF-8") return detail::Utf8Encode(text);
    std::vector<std::byte> result;
    if (charset == "US-ASCII" || charset == "ISO-8859-1") {
        result.reserve(text.size());
        for (const auto unit : text)
            result.push_back(static_cast<std::byte>(unit <= (charset == "US-ASCII" ? 0x7fU : 0xffU) ? unit : '?'));
        return result;
    }
    const bool big = charset != "UTF-16LE";
    if (charset == "UTF-16") {
        result.push_back(std::byte{0xfe});
        result.push_back(std::byte{0xff});
    }
    result.reserve(result.size() + text.size() * 2U);
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto unit = text[i];
        const bool pair = unit >= 0xd800U && unit <= 0xdbffU && i + 1U < text.size() && text[i + 1U] >= 0xdc00U &&
                          text[i + 1U] <= 0xdfffU;
        if (unit >= 0xd800U && unit <= 0xdfffU && !pair) unit = u'\ufffd';
        result.push_back(static_cast<std::byte>(big ? unit >> 8U : unit & 0xffU));
        result.push_back(static_cast<std::byte>(big ? unit & 0xffU : unit >> 8U));
        if (pair) {
            unit = text[++i];
            result.push_back(static_cast<std::byte>(big ? unit >> 8U : unit & 0xffU));
            result.push_back(static_cast<std::byte>(big ? unit & 0xffU : unit >> 8U));
        }
    }
    return result;
}

namespace {
std::uint64_t MemorySwap(std::uint64_t value, unsigned width) {
    std::uint64_t result{};
    for (unsigned i = 0; i < width; ++i) {
        result = (result << 8U) | (value & 255U);
        value >>= 8U;
    }
    return result;
}

std::span<std::byte> MemoryArray(Interpreter& vm, VmObjectRef array, std::int64_t offset, std::int64_t count) {
    if (!array.IsValid()) throw VmJavaThrow{"Ljava/lang/NullPointerException;", "array == null"};
    auto bytes = vm.Model().PrimitiveArrayBytes(array);
    if (offset < 0 || count < 0 || static_cast<std::uint64_t>(offset) > bytes.size() ||
        static_cast<std::uint64_t>(count) > bytes.size() - static_cast<std::uint64_t>(offset))
        throw VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "memory array range"};
    return bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(count));
}

std::span<std::byte> MemoryAddress(Interpreter& vm, std::int64_t address, std::int64_t count, bool write) {
    if (address < 0 || address > UINT32_MAX || count < 0 || count > UINT32_MAX ||
        static_cast<std::uint64_t>(count) > UINT64_C(0x100000000) - static_cast<std::uint64_t>(address))
        throw VmJavaThrow{"Ljava/lang/IndexOutOfBoundsException;", "guest memory range"};
    if (count == 0) return {};
    return {vm.GuestMemory().Resolve(memory::GuestAddress(static_cast<std::uint32_t>(address)),
                                     static_cast<std::uint32_t>(count), write),
            static_cast<std::size_t>(count)};
}

void MemoryCopy(std::span<std::byte> destination, std::span<const std::byte> source, unsigned width, bool swap) {
    if (!swap || width == 1) {
        if (!source.empty()) std::memmove(destination.data(), source.data(), source.size());
        return;
    }
    for (std::size_t offset = 0; offset + width <= source.size(); offset += width) {
        std::array<std::byte, 8> scalar{};
        std::memcpy(scalar.data(), source.data() + offset, width);
        for (unsigned i = 0; i < width; ++i)
            destination[offset + i] = scalar[width - i - 1];
    }
}

std::span<std::byte> MemoryObject(Interpreter& vm, VmObjectRef object, int offset, std::int64_t count, bool write) {
    if (!object.IsValid()) throw VmJavaThrow{"Ljava/lang/NullPointerException;", "memory object == null"};
    if (vm.Buffers().IsBuffer(object)) {
        const auto address = vm.Buffers().DirectAddress(object);
        return MemoryAddress(vm, static_cast<std::int64_t>(address.Value()) + offset, count, write);
    }
    return MemoryArray(vm, object, offset, count);
}
}  // namespace

IntrinsicClassDecl Declare_libcore_io_Memory_Natives() {
    auto b = IntrinsicClassBuilder::Class("Llibcore/io/Memory;");
    b.MergesBootClass();
    for (const auto& [name, type, width] : std::vector<std::tuple<std::string, std::string, unsigned>>{
             {"Byte", "B", 1}, {"Short", "S", 2}, {"Int", "I", 4}, {"Long", "J", 8}}) {
        b.StaticMethod(
            "peek" + name, "(J" + std::string(width == 1 ? "" : "Z") + ")" + type,
            [width](IntrinsicContext& c) {
                const auto bytes = MemoryAddress(c.vm, c.arguments[0].AsLong(), width, false);
                std::uint64_t bits{};
                std::memcpy(&bits, bytes.data(), width);
                if (width > 1 && c.arguments[1].AsInt()) {
                    bits = MemorySwap(bits, width);
                }
                if (width == 8) return VmValue::Long(std::bit_cast<std::int64_t>(bits));
                if (width == 1) return VmValue::Int(std::bit_cast<std::int8_t>(static_cast<std::uint8_t>(bits)));
                if (width == 2) return VmValue::Int(std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(bits)));
                return VmValue::Int(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(bits)));
            },
            kAccPublic | kAccNative);
        b.StaticMethod(
            "poke" + name, "(J" + type + (width == 1 ? "" : "Z") + ")V",
            [width](IntrinsicContext& c) {
                auto bytes = MemoryAddress(c.vm, c.arguments[0].AsLong(), width, true);
                auto bits = width == 8 ? static_cast<std::uint64_t>(c.arguments[1].AsLong())
                                       : static_cast<std::uint64_t>(static_cast<std::uint32_t>(c.arguments[1].AsInt()));
                if (width > 1 && c.arguments[2].AsInt()) {
                    bits = MemorySwap(bits, width);
                }
                std::memcpy(bytes.data(), &bits, width);
                return VmValue::Void();
            },
            kAccPublic | kAccNative);
    }
    for (const auto& [name, type, width] :
         std::vector<std::tuple<std::string, std::string, unsigned>>{{"Byte", "B", 1},
                                                                     {"Char", "C", 2},
                                                                     {"Short", "S", 2},
                                                                     {"Int", "I", 4},
                                                                     {"Float", "F", 4},
                                                                     {"Long", "J", 8},
                                                                     {"Double", "D", 8}}) {
        for (const bool poke : {false, true}) {
            b.StaticMethod(
                std::string(poke ? "poke" : "peek") + name + "Array",
                "(J[" + type + "II" + (width == 1 ? "" : "Z") + ")V",
                [width, poke](IntrinsicContext& c) {
                    const auto offset = static_cast<std::int64_t>(c.arguments[2].AsInt()) * width;
                    const auto count = static_cast<std::int64_t>(c.arguments[3].AsInt()) * width;
                    auto array = MemoryArray(c.vm, c.arguments[1].ref, offset, count);
                    auto memory = MemoryAddress(c.vm, c.arguments[0].AsLong(), count, !poke ? false : true);
                    const bool swap = width > 1 && c.arguments[4].AsInt();
                    if (poke)
                        MemoryCopy(memory, array, width, swap);
                    else
                        MemoryCopy(array, memory, width, swap);
                    return VmValue::Void();
                },
                kAccPublic | kAccNative);
        }
    }
    b.StaticMethod(
        "memmove", "(Ljava/lang/Object;ILjava/lang/Object;IJ)V",
        [](IntrinsicContext& c) {
            const auto count = c.arguments[4].AsLong();
            auto dst = MemoryObject(c.vm, c.arguments[0].ref, c.arguments[1].AsInt(), count, true);
            auto src = MemoryObject(c.vm, c.arguments[2].ref, c.arguments[3].AsInt(), count, false);
            MemoryCopy(dst, src, 1, false);
            return VmValue::Void();
        },
        kAccPublic | kAccNative);
    for (const bool put : {false, true}) {
        b.StaticMethod(
            put ? "unsafeBulkPut" : "unsafeBulkGet",
            put ? "([BIILjava/lang/Object;IIZ)V" : "(Ljava/lang/Object;II[BIIZ)V",
            [put](IntrinsicContext& c) {
                const auto width = c.arguments[5].AsInt();
                const auto count = c.arguments[2].AsInt();
                const bool swap = c.arguments[6].AsInt() != 0;
                auto dst = MemoryArray(c.vm, c.arguments[0].ref,
                                       static_cast<std::int64_t>(c.arguments[1].AsInt()) * (put ? 1 : width), count);
                auto src = MemoryArray(c.vm, c.arguments[3].ref,
                                       static_cast<std::int64_t>(c.arguments[4].AsInt()) * (put ? width : 1), count);
                if (!swap || width == 2 || width == 4 || width == 8)
                    MemoryCopy(dst, src, static_cast<unsigned>(width), swap);
                return VmValue::Void();
            },
            kAccPublic | kAccNative);
    }
    return std::move(b).Build();
}

void AppendJavaNio(std::vector<IntrinsicClassDecl>& catalog) {
    auto order = IntrinsicClassBuilder::Class("Ljava/nio/ByteOrder;");
    order.MergesBootClass();
    order.StaticMethod(
        "isLittleEndian", "()Z", [](IntrinsicContext&) { return VmValue::Int(1); }, kAccPrivate | kAccNative);
    catalog.push_back(std::move(order).Build());
    catalog.push_back(Declare_java_nio_charset_Charsets_Natives());
    catalog.push_back(Declare_libcore_io_Memory_Natives());
    catalog.push_back(Declare_java_nio_FileChannelImpl_Overrides());
}
}  // namespace ogplay::runtime::dexvm::intrinsics
