#include "media_native.h"
#include "ogplay/audio/encoded_audio_stream.h"
#include <algorithm>

namespace ogplay::runtime::android_intrinsics {
audio::EncodedAudioSource DescriptorSource(const Context&, dx::IntrinsicContext&, dx::VmObjectRef, std::int64_t,
                                           std::int64_t);

namespace {
using namespace media;

struct LocalSource final : video::VideoDataSource {
    std::shared_ptr<const audio::EncodedAudioDataSource> data;

    uint64_t Size() const noexcept override { return data->Size(); }

    size_t ReadAt(uint64_t offset, std::span<std::byte> bytes) const override { return data->ReadAt(offset, bytes); }
};

struct JavaSource final : video::VideoDataSource {
    dx::Interpreter& vm;
    Ref source;
    int64_t size;

    JavaSource(dx::Interpreter& vm_, Ref ref)
        : vm(vm_), source(ref), size(CallAndroidMethod(vm, ref, "getSize", "()J").AsLong()) {}

    uint64_t Size() const noexcept override { return size < 0 ? INT64_MAX : static_cast<uint64_t>(size); }

    size_t ReadAt(uint64_t pos, std::span<std::byte> out) const override {
        auto n = static_cast<int>(out.size());
        auto bytes = vm.Model().NewPrimitiveArray(vm.Linker().ResolveDescriptor("[B"), JniPrimitiveKind::byte, n);
        auto guard = vm.ProtectReferences(std::array{bytes});
        int count = CallAndroidMethod(vm, source, "readAt", "(J[BI)I",
                                      {Value::Long(static_cast<int64_t>(pos)), Value::Ref(bytes), Value::Int(n)})
                        .AsInt();
        if (count > n) throw video::VideoPlayerError("DataSource.readAt overrun");
        if (count <= 0) return 0;
        std::memcpy(out.data(), vm.Model().PrimitiveArrayBytes(bytes).data(), static_cast<size_t>(count));
        return static_cast<size_t>(count);
    }
};

struct Selection {
    size_t track;
    std::optional<video::MediaSample> sample;
    bool ended{};
};

struct Extractor final : DexVmAndroidContext::MediaNative {
    Ref callback;
    bool busy{};
    std::unique_ptr<video::MediaExtractor> reader;
    std::vector<Selection> selected;

    void Trace(const dx::VmRootVisitor& visit) const override {
        if (callback.IsValid()) visit(callback);
    }

    Selection* Current() {
        Selection* best = nullptr;
        for (auto& item : selected) {
            if (!item.sample && !item.ended) {
                item.sample = reader->Read(item.track);
                item.ended = !item.sample;
            }
            if (item.sample && (!best || item.sample->time_us < best->sample->time_us)) best = &item;
        }
        return best;
    }
};

struct Active {
    Extractor& e;

    explicit Active(Extractor& state) : e(state) {
        Require(!e.busy);
        e.busy = true;
    }

    ~Active() { e.busy = false; }
};
}  // namespace

Decl Declare_android_media_MediaExtractor_Natives(const Context& context) {
    using namespace media;
    auto b = dx::IntrinsicClassBuilder::Class("Landroid/media/MediaExtractor;", "Ljava/lang/Object;");
    Init(b);
    b.DirectMethod(
        "native_setup", "()V",
        [context](Call& c) {
            SetOwner(c, context, std::make_shared<Extractor>());
            return Value::Void();
        },
        privFinal);
    auto release = [context](Call& c) {
        if (context->media_natives.contains(c.receiver.Value())) {
            auto e = Get<Extractor>(c, context);
            Require(!e->busy);
            SetOwner(c, context, {});
            if (e->callback.IsValid()) (void)CallAndroidMethod(c.vm, e->callback, "close", "()V");
        }
        return Value::Void();
    };
    b.DirectMethod("native_finalize", "()V", release, privFinal);
    b.VirtualMethod("release", "()V", release, pubFinal);
    auto source = [context](Call& c) {
        auto e = Get<Extractor>(c, context);
        Active active(*e);
        auto ref = c.arguments[0].ref;
        Require(ref.IsValid(), argumentError);
        Require(!e->reader, ioError);
        try {
            if (c.arguments.size() == 1) {
                auto data = std::make_shared<JavaSource>(c.vm, ref);
                try {
                    e->reader = std::make_unique<video::MediaExtractor>(data);
                } catch (...) {
                    (void)CallAndroidMethod(c.vm, ref, "close", "()V");
                    throw;
                }
                e->callback = ref;
            } else {
                audio::EncodedAudioSource source;
                if (c.arguments[1].kind == Value::Kind::ref) {
                    auto path = c.vm.StringUtf8(ref);
                    if (path.starts_with("file://"))
                        path.erase(0, 7);
                    else if (path.find("://") != std::string::npos) {
                        Missing(c, "MediaExtractor.networkSource");
                        throw dx::VmJavaThrow{ioError, "network media is unsupported"};
                    }
                    source.kind = audio::EncodedAudioSource::Kind::vfs_path;
                    source.name = path;
                    source.length = UINT64_MAX;
                } else
                    source = DescriptorSource(context, c, ref, c.arguments[1].AsLong(), c.arguments[2].AsLong());
                auto local = std::make_shared<LocalSource>();
                local->data = LoadEncodedAudioSource(*context, source);
                if (source.lease) context->encoded_audio_leases.erase(source.lease);
                Require(local->data != nullptr, ioError);
                std::unique_ptr<video::MediaExtractor> reader;
                Blocking(c, [&] { reader = std::make_unique<video::MediaExtractor>(local); });
                Require(Get<Extractor>(c, context) == e);
                e->reader = std::move(reader);
            }
        } catch (const video::VideoCodecUnsupportedError& err) {
            Missing(c, "codec." + err.codec());
            throw dx::VmJavaThrow{ioError, err.what()};
        } catch (const video::VideoPlayerError& err) {
            throw dx::VmJavaThrow{ioError, err.what()};
        }
        return Value::Void();
    };
    b.DirectMethod("setDataSource", "(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V", source, privFinal);
    b.VirtualMethod("setDataSource", "(Ljava/io/FileDescriptor;JJ)V", source, pubFinal);
    b.VirtualMethod("setDataSource", "(Landroid/media/DataSource;)V", source, pubFinal);
    b.VirtualMethod(
        "getTrackCount", "()I",
        [context](Call& c) {
            auto e = Get<Extractor>(c, context);
            return Value::Int(e->reader ? static_cast<int>(e->reader->Tracks().size()) : 0);
        },
        pubFinal);
    auto track = [context](Call& c) {
        auto e = Get<Extractor>(c, context);
        Require(!e->busy);
        auto i = static_cast<size_t>(c.arguments[0].AsInt());
        Require(e->reader && i < e->reader->Tracks().size(), argumentError);
        return std::pair{e, i};
    };
    b.DirectMethod(
        "getTrackFormatNative", "(I)Ljava/util/Map;",
        [track](Call& c) {
            auto [e, i] = track(c);
            return FormatMap(c.vm, e->reader->Tracks()[i]);
        },
        priv);
    b.DirectMethod(
        "getFileFormatNative", "()Ljava/util/Map;",
        [context](Call& c) {
            auto e = Get<Extractor>(c, context);
            Require(e->reader != nullptr, argumentError);
            video::MediaFormat f;
            f.mime = e->reader->FileMime();
            return FormatMap(c.vm, f);
        },
        priv);
    b.VirtualMethod(
        "selectTrack", "(I)V",
        [track](Call& c) {
            auto [e, i] = track(c);
            if (std::ranges::find(e->selected, i, &Selection::track) == e->selected.end())
                e->selected.push_back({i, {}, false});
            return Value::Void();
        },
        pub);
    b.VirtualMethod(
        "unselectTrack", "(I)V",
        [track](Call& c) {
            auto [e, i] = track(c);
            if (std::erase_if(e->selected, [i](auto& t) { return t.track == i; })) e->reader->Reset(i);
            return Value::Void();
        },
        pub);
    b.VirtualMethod(
        "seekTo", "(JI)V",
        [context](Call& c) {
            auto e = Get<Extractor>(c, context);
            Active active(*e);
            int mode = c.arguments[1].AsInt();
            Require(mode >= 0 && mode <= 2, argumentError);
            try {
                for (auto& item : e->selected) {
                    item.sample.reset();
                    item.ended = false;
                    e->reader->Seek(item.track, c.arguments[0].AsLong(), static_cast<video::SeekMode>(mode));
                }
            } catch (const video::VideoPlayerError& err) {
                throw dx::VmJavaThrow{argumentError, err.what()};
            }
            return Value::Void();
        },
        pub);
    auto sample = [context](auto operation) {
        return [context, operation](Call& c) {
            auto e = Get<Extractor>(c, context);
            Active active(*e);
            try {
                return operation(c, e->Current());
            } catch (const video::VideoPlayerError& err) {
                throw dx::VmJavaThrow{argumentError, err.what()};
            }
        };
    };
    b.VirtualMethod("advance", "()Z", sample([](Call&, Selection* s) {
                        if (s) s->sample.reset();
                        return Value::Int(s != nullptr);
                    }),
                    pub);
    b.VirtualMethod("getSampleTime", "()J",
                    sample([](Call&, Selection* s) { return Value::Long(s ? s->sample->time_us : -1); }), pub);
    b.VirtualMethod("getSampleTrackIndex", "()I",
                    sample([](Call&, Selection* s) { return Value::Int(s ? static_cast<int>(s->track) : -1); }), pub);
    b.VirtualMethod("getSampleFlags", "()I",
                    sample([](Call&, Selection* s) { return Value::Int(s ? s->sample->sync : -1); }), pub);
    b.VirtualMethod("readSampleData", "(Ljava/nio/ByteBuffer;I)I", sample([](Call& c, Selection* s) {
                        auto ref = c.arguments[0].ref;
                        Require(ref.IsValid(), argumentError);
                        auto view = c.vm.Buffers().Read(ref);
                        int offset = c.arguments[1].AsInt();
                        if (!view.direct) {
                            Require(view.array.IsValid() && !view.read_only, argumentError);
                            view.capacity = c.vm.Model().ArrayLength(view.array);
                            view.array_byte_offset = 0;
                        }
                        Require(offset >= 0 && offset <= view.capacity, argumentError);
                        if (!s) return Value::Int(-1);
                        auto& data = s->sample->data;
                        Require(data.size() <= static_cast<size_t>(view.capacity - offset), argumentError);
                        auto out = c.vm.Buffers().Bytes(view, static_cast<uint32_t>(offset),
                                                        static_cast<uint32_t>(data.size()), true);
                        std::memcpy(out.data(), data.data(), data.size());
                        return Value::Int(static_cast<int>(data.size()));
                    }),
                    pub);
    b.VirtualMethod(
        "getSampleCryptoInfo", "(Landroid/media/MediaCodec$CryptoInfo;)Z",
        [context](Call& c) {
            Get<Extractor>(c, context);
            return Value::Int(0);
        },
        pub);
    b.VirtualMethod(
        "getCachedDuration", "()J",
        [context](Call& c) {
            Get<Extractor>(c, context);
            return Value::Long(-1);
        },
        pub);
    b.VirtualMethod(
        "hasCacheReachedEndOfStream", "()Z",
        [context](Call& c) {
            Get<Extractor>(c, context);
            return Value::Int(1);
        },
        pub);
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
