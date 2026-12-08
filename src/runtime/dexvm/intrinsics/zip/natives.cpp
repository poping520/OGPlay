// API19 java_util_zip_{Deflater,Inflater}.cpp and the audited ZIP native boundary.
#include "natives.h"
#include "runtime.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>

#include "ogplay/runtime/dexvm/io_runtime.h"

namespace ogplay::runtime::dexvm::intrinsics::zip {
std::span<std::byte> Bytes(IntrinsicContext& c, std::size_t index, std::int32_t offset, std::int32_t count) {
    auto& model = c.vm.Model();
    const auto array = IntrinsicCall(c).NonNullRef(index, "array");
    if (model.PrimitiveArrayKind(array) != JniPrimitiveKind::byte)
        throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "ZIP requires byte[]"};
    const auto length = model.ArrayLength(array);
    if (offset < 0 || count < 0 || offset > length || count > length - offset)
        throw VmJavaThrow{"Ljava/lang/ArrayIndexOutOfBoundsException;", "invalid ZIP buffer range"};
    return model.PrimitiveArrayBytes(array).subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(count));
}

namespace {
constexpr auto native = kAccPrivate | kAccNative;
constexpr std::size_t chunk_size = 65536;

template <class T>
constexpr bool inflating = std::is_same_v<T, ZipNativeRuntime::Inflater>;

void Check(int error, const char* type) {
    if (error != Z_OK) throw VmJavaThrow{error == Z_MEM_ERROR ? "Ljava/lang/OutOfMemoryError;" : type, zError(error)};
}

template <class T, class Action>
VmValue WithStream(IntrinsicContext& c, std::size_t token_index, Action action) {
    const auto peer = c.vm.ZipNatives().Get<T>(IntrinsicCall(c).Long(token_index));
    const std::lock_guard lock(peer->mutex);
    return action(*peer);
}

template <class T>
VmValue Create(IntrinsicContext& c) {
    auto peer = std::make_shared<T>();
    IntrinsicCall call(c);
    int error;
    if constexpr (inflating<T>) {
        peer->z.adler = 1;
        error = inflateInit2(&peer->z, call.Int(0) ? -15 : 15);
    } else {
        error = deflateInit2(&peer->z, call.Int(0), Z_DEFLATED, call.Int(2) ? -15 : 15, 8, call.Int(1));
    }
    Check(error, "Ljava/lang/IllegalArgumentException;");
    peer->initialized = true;
    return VmValue::Long(c.vm.ZipNatives().Add(std::move(peer)));
}

template <class T>
VmValue Input(IntrinsicContext& c) {
    const auto source = Bytes(c, 0, IntrinsicCall(c).Int(1), IntrinsicCall(c).Int(2));
    return WithStream<T>(c, 3, [&](auto& peer) {
        std::vector<std::byte> input(std::max<std::size_t>(source.size(), 1));
        for (std::size_t offset = 0; offset < source.size(); offset += chunk_size) {
            const auto count = std::min(chunk_size, source.size() - offset);
            std::memcpy(input.data() + offset, source.data() + offset, count);
        }
        peer.input = std::move(input);
        peer.z.next_in = reinterpret_cast<Bytef*>(peer.input.data());
        peer.z.avail_in = static_cast<uInt>(source.size());
        return VmValue::Void();
    });
}

template <class T>
VmValue Dictionary(IntrinsicContext& c) {
    const auto bytes = Bytes(c, 0, IntrinsicCall(c).Int(1), IntrinsicCall(c).Int(2));
    return WithStream<T>(c, 3, [&](auto& peer) {
        // Borrow the checked array synchronously: no unbounded temporary copy.
        const Bytef empty{};
        const auto* data = bytes.empty() ? &empty : reinterpret_cast<const Bytef*>(bytes.data());
        const auto count = static_cast<uInt>(bytes.size());
        const auto error =
            inflating<T> ? inflateSetDictionary(&peer.z, data, count) : deflateSetDictionary(&peer.z, data, count);
        Check(error, "Ljava/lang/IllegalArgumentException;");
        return VmValue::Void();
    });
}

struct Fields {
    IntrinsicFieldHandle in_read, finished;
    std::optional<IntrinsicFieldHandle> needs_dictionary;
};

template <class T>
VmValue Process(IntrinsicContext& c, Fields fields) {
    IntrinsicCall call(c);
    const auto output = Bytes(c, 0, call.Int(1), call.Int(2));
    const auto flush = inflating<T> ? Z_SYNC_FLUSH : call.Int(4);
    if (!inflating<T> && flush != Z_NO_FLUSH && flush != Z_SYNC_FLUSH && flush != Z_FULL_FLUSH && flush != Z_FINISH)
        throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "invalid ZIP flush mode"};
    return WithStream<T>(c, 3, [&](auto& peer) {
        const auto available = peer.z.avail_in;
        std::size_t written = 0;
        int error;
        std::array<std::byte, chunk_size> buffer;
        do {
            const auto capacity = std::min(output.size() - written, buffer.size());
            peer.z.next_out = reinterpret_cast<Bytef*>(buffer.data());
            peer.z.avail_out = static_cast<uInt>(capacity);
            error = inflating<T> ? inflate(&peer.z, Z_SYNC_FLUSH) : deflate(&peer.z, flush);
            const auto produced = capacity - peer.z.avail_out;
            peer.z.next_out = nullptr;
            peer.z.avail_out = 0;
            if (error != Z_OK && error != Z_STREAM_END && error != Z_BUF_ERROR &&
                !(inflating<T> && error == Z_NEED_DICT))
                Check(error, "Ljava/util/zip/DataFormatException;");
            if (produced != 0) std::memcpy(output.data() + written, buffer.data(), produced);
            written += produced;
            if (error != Z_OK || produced < capacity || capacity == 0) break;
        } while (written < output.size());
        // Java int addition wraps, including a deliberately corrupted inRead field.
        const auto in_read = static_cast<std::uint32_t>(call.GetInt(fields.in_read)) + available - peer.z.avail_in;
        call.SetInt(fields.in_read, std::bit_cast<std::int32_t>(in_read));
        if (error == Z_STREAM_END) call.SetInt(fields.finished, 1);
        if (fields.needs_dictionary && error == Z_NEED_DICT) call.SetInt(*fields.needs_dictionary, 1);
        return VmValue::Int(static_cast<std::int32_t>(written));
    });
}

VmValue FileInput(IntrinsicContext& c) {
    IntrinsicCall call(c);
    const auto fd = call.NonNullRef(0, "fd");
    const auto offset = call.Long(1);
    const auto count = call.Int(2);
    if (count < 0) throw VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "byteCount < 0"};
    return WithStream<ZipNativeRuntime::Inflater>(c, 3, [&](auto& peer) {
        if (peer.input.size() < static_cast<std::size_t>(count)) peer.input.resize(static_cast<std::size_t>(count));
        peer.z.next_in = reinterpret_cast<Bytef*>(peer.input.data());
        peer.z.avail_in = 0;
        try {
            // API19 lseek uses signed 32-bit off_t. Preserve its overflow boundary.
            if (offset < std::numeric_limits<std::int32_t>::min() || offset > std::numeric_limits<std::int32_t>::max())
                throw IoRuntimeError("Value too large for defined data type", 75);
            const auto type = c.vm.Linker().ResolveDescriptor("Ljava/io/FileDescriptor;");
            const auto field = c.vm.Linker().FindFieldRecursive(type, "descriptor", "I");
            if (!field) throw DexVmError{DexVmErrorReason::unresolved_reference, "FileDescriptor.descriptor"};
            const auto handle =
                std::bit_cast<std::int32_t>(c.vm.Model().InstanceSlots(fd)[c.vm.Linker().Field(*field).slot].bits);
            auto& io = c.vm.IO();
            static_cast<void>(io.ResolveDescriptor(fd, handle));
            if (offset < 0) throw IoRuntimeError("Invalid argument", 22);
            for (;;) {
                try {
                    io.SetFileOffset(fd, static_cast<std::uint64_t>(offset));
                    break;
                } catch (const IoRuntimeError& error) {
                    if (error.ErrorNumber() != 4) throw;
                }
            }
            std::size_t total = 0;
            while (total < static_cast<std::size_t>(count)) {
                try {
                    const auto n = io.ReadFileStream(
                        fd, std::span(peer.input)
                                .subspan(total, std::min(chunk_size, static_cast<std::size_t>(count) - total)));
                    if (n == 0) break;
                    total += n;
                } catch (const IoRuntimeError& error) {
                    if (error.ErrorNumber() != 4) throw;  // EINTR
                }
            }
            peer.z.avail_in = static_cast<uInt>(total);
            return VmValue::Int(static_cast<std::int32_t>(total));
        } catch (const IoRuntimeError& error) {
            throw VmJavaThrow{"Ljava/io/IOException;",
                              std::string(error.what()) + " (errno " + std::to_string(error.ErrorNumber()) + ")"};
        }
    });
}

template <class T>
void Common(IntrinsicClassBuilder& b) {
    b.DirectMethod("setInputImpl", "([BIIJ)V", Input<T>, native);
    b.DirectMethod("setDictionaryImpl", "([BIIJ)V", Dictionary<T>, native);
    b.DirectMethod(
        "endImpl", "(J)V",
        [](IntrinsicContext& c) {
            c.vm.ZipNatives().Free<T>(IntrinsicCall(c).Long(0));
            return VmValue::Void();
        },
        native);
    b.DirectMethod(
        "resetImpl", "(J)V",
        [](IntrinsicContext& c) {
            return WithStream<T>(c, 0, [](auto& peer) {
                Check(inflating<T> ? inflateReset(&peer.z) : deflateReset(&peer.z),
                      "Ljava/lang/IllegalArgumentException;");
                std::vector<std::byte>().swap(peer.input);
                peer.z.next_in = nullptr;
                peer.z.avail_in = 0;
                return VmValue::Void();
            });
        },
        native);
    b.DirectMethod(
        "getAdlerImpl", "(J)I",
        [](IntrinsicContext& c) {
            return WithStream<T>(c, 0, [](auto& peer) {
                return VmValue::Int(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(peer.z.adler)));
            });
        },
        native);
    for (const bool input : {true, false})
        b.DirectMethod(
            input ? "getTotalInImpl" : "getTotalOutImpl", "(J)J",
            [input](IntrinsicContext& c) {
                return WithStream<T>(c, 0, [input](auto& peer) {
                    // API19 uLong is 32-bit even on LP64 hosts.
                    return VmValue::Long(static_cast<std::uint32_t>(input ? peer.z.total_in : peer.z.total_out));
                });
            },
            native);
}
}  // namespace

IntrinsicClassDecl Declare_java_util_zip_Deflater_Natives() {
    auto b = IntrinsicClassBuilder::Class("Ljava/util/zip/Deflater;");
    b.MergesBootClass();
    Fields fields{
        b.BoundInstanceField("inRead", "I", kAccPrivate), b.BoundInstanceField("finished", "Z", kAccPrivate), {}};
    Common<ZipNativeRuntime::Deflater>(b);
    b.DirectMethod("createStream", "(IIZ)J", Create<ZipNativeRuntime::Deflater>, native);
    b.DirectMethod(
        "deflateImpl", "([BIIJI)I",
        [fields](IntrinsicContext& c) { return Process<ZipNativeRuntime::Deflater>(c, fields); }, native);
    b.DirectMethod(
        "setLevelsImpl", "(IIJ)V",
        [](IntrinsicContext& c) {
            return WithStream<ZipNativeRuntime::Deflater>(c, 2, [&](auto& peer) {
                peer.z.next_out = nullptr;
                peer.z.avail_out = 0;
                Check(deflateParams(&peer.z, IntrinsicCall(c).Int(0), IntrinsicCall(c).Int(1)),
                      "Ljava/lang/IllegalStateException;");
                return VmValue::Void();
            });
        },
        native);
    return std::move(b).Build();
}

IntrinsicClassDecl Declare_java_util_zip_Inflater_Natives() {
    auto b = IntrinsicClassBuilder::Class("Ljava/util/zip/Inflater;");
    b.MergesBootClass();
    Fields fields{b.BoundInstanceField("inRead", "I", kAccPrivate), b.BoundInstanceField("finished", "Z", kAccPrivate),
                  b.BoundInstanceField("needsDictionary", "Z", kAccPrivate)};
    Common<ZipNativeRuntime::Inflater>(b);
    b.DirectMethod("createStream", "(Z)J", Create<ZipNativeRuntime::Inflater>, native);
    b.DirectMethod(
        "inflateImpl", "([BIIJ)I",
        [fields](IntrinsicContext& c) { return Process<ZipNativeRuntime::Inflater>(c, fields); }, native);
    b.DirectMethod("setFileInputImpl", "(Ljava/io/FileDescriptor;JIJ)I", FileInput, native);
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::dexvm::intrinsics::zip
