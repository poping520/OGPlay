#include "rom_window.h"
#include "media_native.h"
#include <algorithm>
#include <deque>

namespace ogplay::runtime::android_intrinsics {
namespace {
using namespace media;
constexpr int slots = 4;
constexpr int configFlag = 2, eosFlag = 4;

struct Input {
    video::MediaSample sample;
    int flags{};
};

struct Output {
    video::DecodedSample sample;
    bool eos{};
};

struct Run {
    explicit Run(const video::MediaFormat& format) : decoder(format) {}

    video::MediaDecoder decoder;
    std::deque<Input> packets;
    std::optional<Output> pending;
    std::array<std::optional<Output>, slots> held;
    std::array<bool, slots> owned{};
    bool busy{}, queued_eos{}, draining{}, ended{}, failed{}, format_changed{}, buffers_changed{};
    bool waiting_input{}, waiting_output{};
    int64_t eos_time{};
    video::MediaFormat format;
};

int ImageSize(int w, int h) {
    return w * h + 2 * ((w + 1) / 2) * ((h + 1) / 2);
}

struct Codec final : DexVmAndroidContext::MediaNative {
    video::DecoderInfo info;
    video::MediaFormat config;
    Ref surface;
    memory::GuestAddress window;
    std::unique_ptr<DexVmAndroidContext::MediaSurfaceProducer> producer;
    std::array<Ref, slots> inputs, outputs;
    int capacity{};
    std::shared_ptr<Run> run;
    DexVmAndroidContext& context;
    uint64_t sequence{};

    explicit Codec(DexVmAndroidContext& owner) : context(owner) {}

    void Trace(const dx::VmRootVisitor& visit) const override {
        if (surface.IsValid()) visit(surface);
        for (auto ref : inputs)
            if (ref.IsValid()) visit(ref);
        for (auto ref : outputs)
            if (ref.IsValid()) visit(ref);
    }

    void Wake() {
        {
            std::scoped_lock lock(context.scheduler_mutex);
            ++sequence;
        }
        context.scheduler_changed.notify_all();
    }

    void Retire() override {
        run.reset();
        producer.reset();
        surface = Ref{};
        window = memory::GuestAddress{};
        config = {};
        inputs.fill(Ref{});
        outputs.fill(Ref{});
        Wake();
    }

    std::shared_ptr<Run> Started() const {
        Require(run && !run->failed);
        return run;
    }

    void AllocateOutput(dx::Interpreter& vm, int size) {
        if (!surface.IsValid())
            for (auto& ref : outputs)
                ref = DirectBuffer(vm, size);
        capacity = size;
    }

    void Configure(Call& c, const Context& owner) {
        Require(config.mime.empty());
        auto f = ReadFormat(c);
        if (c.arguments[3].ref.IsValid() || (c.arguments[4].AsInt() & 1)) {
            Missing(c, c.arguments[3].ref.IsValid() ? "MediaCodec.MediaCrypto" : "MediaCodec.encoder");
            throw dx::VmJavaThrow{stateError, "only clear decoding is supported"};
        }
        bool video = info.mime.starts_with("video/");
        Require(f.mime == info.mime && f.max_input <= 8 * 1024 * 1024);
        if (video)
            Require(f.width > 0 && f.width <= 4096 && f.height > 0 && f.height <= 4096);
        else
            Require(f.channels > 0 && f.channels <= 8 && f.sample_rate >= 4000 && f.sample_rate <= 192000);
        auto target = c.arguments[2].ref;
        if (target.IsValid()) {
            Require(video);
            if (auto w = ResolveRomSurfaceWindow(c.vm, owner, target))
                window = w->identity;
            else {
                auto stream = ResolveAndroidSurfaceStream(c.vm, context, target);
                Require(stream != nullptr, argumentError);
                auto p = std::make_unique<DexVmAndroidContext::MediaSurfaceProducer>();
                p->stream = stream;
                try {
                    p->lease = stream->Connect();
                } catch (const std::logic_error& err) {
                    throw dx::VmJavaThrow{stateError, err.what()};
                }
                producer = std::move(p);
            }
        }
        surface = target;
        config = std::move(f);
    }

    void Start(Call& c) {
        Require(!run && !config.mime.empty());
        int size = config.width ? ImageSize(config.width, config.height) : 65536;
        int input = std::max(config.max_input, config.width ? std::clamp(size / 2, 65536, 1024 * 1024) : 65536);
        for (auto& ref : inputs)
            ref = DirectBuffer(c.vm, input);
        AllocateOutput(c.vm, size);
        run = std::make_shared<Run>(config);
    }

    void Pump(Call& c, const std::shared_ptr<Run>& r) {
        if (r->busy || r->ended || r->pending) return;
        const bool render = surface.IsValid();
        r->busy = true;
        // Only the decoder and moved packets leave the VM lock. A flush can
        // retire this generation while receive_frame is running.
        try {
            for (;;) {
                std::optional<Input> packet;
                if (!r->packets.empty()) {
                    packet = std::move(r->packets.front());
                    r->packets.pop_front();
                }
                std::optional<video::DecodedSample> result;
                bool sent = false, drained = false;
                Blocking(c, [&] {
                    result = r->decoder.Receive(render);
                    if (result || !packet) return;
                    auto& p = *packet;
                    if (!p.sample.data.empty()) {
                        if (p.flags & configFlag)
                            r->decoder.ConfigurePacket(std::move(p.sample.data));
                        else
                            r->decoder.Send(&p.sample);
                    }
                    sent = true;
                    result = r->decoder.Receive(render);
                    if ((p.flags & eosFlag) && !result) {
                        r->decoder.Send(nullptr);
                        drained = true;
                        result = r->decoder.Receive(render);
                    }
                });
                Require(run == r);
                if (packet && !sent) r->packets.push_front(std::move(*packet));
                if (sent && (packet->flags & eosFlag)) {
                    r->eos_time = packet->sample.time_us;
                    if (!drained)
                        r->packets.push_front({{}, eosFlag});
                    else
                        r->draining = true;
                }
                if (result) {
                    auto& f = result->format;
                    if (f.width != r->format.width || f.height != r->format.height ||
                        f.channels != r->format.channels || f.sample_rate != r->format.sample_rate) {
                        r->format = f;
                        r->format_changed = true;
                        if (auto log = c.vm.Log())
                            log->Write(base::LogLevel::info, "runtime.media.codec",
                                       info.name + " decoded " + f.mime + " " + std::to_string(f.width) + "x" +
                                           std::to_string(f.height) + " rate=" + std::to_string(f.sample_rate));
                    }
                    r->pending = Output{std::move(*result), false};
                    break;
                }
                if (r->draining) {
                    auto& eos = r->pending.emplace();
                    eos.eos = true;
                    eos.sample.time_us = r->eos_time;
                    r->ended = true;
                    break;
                }
                if (r->packets.empty()) break;
            }
        } catch (const video::VideoPlayerError& err) {
            r->failed = true;
            r->busy = false;
            Wake();
            throw dx::VmJavaThrow{stateError, err.what()};
        }
        r->busy = false;
        Wake();
    }

    void Queue(Call& c) {
        auto r = Started();
        auto i = static_cast<size_t>(c.arguments[0].AsInt());
        int offset = c.arguments[1].AsInt(), size = c.arguments[2].AsInt(), flags = c.arguments[4].AsInt();
        Require(i < slots && r->owned[i] && !r->queued_eos);
        auto view = c.vm.Buffers().Read(inputs[i]);
        Require(offset >= 0 && size >= 0 && offset <= view.capacity && size <= view.capacity - offset);
        auto bytes = c.vm.Buffers().Bytes(view, static_cast<uint32_t>(offset), static_cast<uint32_t>(size), false);
        Input p;
        p.sample.data.resize(bytes.size());
        if (size) std::memcpy(p.sample.data.data(), bytes.data(), bytes.size());
        p.sample.time_us = c.arguments[3].AsLong();
        p.sample.sync = (flags & 1) != 0;
        p.flags = flags;
        r->packets.push_back(std::move(p));
        r->owned[i] = false;
        r->queued_eos = (flags & eosFlag) != 0;
        Wake();
        Pump(c, r);
    }

    int TryInput(Run& r) {
        if (r.queued_eos || r.packets.size() + static_cast<size_t>(std::ranges::count(r.owned, true)) >= slots)
            return -1;
        for (size_t i = 0; i < slots; ++i)
            if (!r.owned[i]) {
                r.owned[i] = true;
                return static_cast<int>(i);
            }
        return -1;
    }

    int TryOutput(Call& c, const std::shared_ptr<Run>& r) {
        if (!r->pending && !r->busy) Pump(c, r);
        if (!r->pending) return -1;
        auto& sample = r->pending->sample;
        int size = static_cast<int>(sample.bytes.size());
        if (size > capacity) {
            if (std::ranges::any_of(r->held, [](auto& h) { return h.has_value(); })) return -1;
            AllocateOutput(c.vm, size);
            r->buffers_changed = true;
        }
        if (std::exchange(r->buffers_changed, false)) return -3;
        if (std::exchange(r->format_changed, false)) return -2;
        for (size_t i = 0; i < slots; ++i) {
            if (r->held[i]) continue;
            if (size) {
                auto view = c.vm.Buffers().Read(outputs[i]);
                auto dst = c.vm.Buffers().Bytes(view, 0, static_cast<uint32_t>(size), true);
                std::memcpy(dst.data(), sample.bytes.data(), sample.bytes.size());
                video::MediaBytes{}.swap(sample.bytes);
            }
            if (sample.rgba) size = ImageSize(sample.format.width, sample.format.height);
            (void)CallAndroidMethod(c.vm, c.arguments[0].ref, "set", "(IIJI)V",
                                    {Value::Int(0), Value::Int(size), Value::Long(sample.time_us),
                                     Value::Int(r->pending->eos ? eosFlag
                                                : sample.sync   ? 1
                                                                : 0)});
            r->held[i] = std::exchange(r->pending, std::nullopt);
            Wake();
            return static_cast<int>(i);
        }
        return -1;
    }

    int Dequeue(Call& c, bool input) {
        auto r = Started();
        auto& waiting = input ? r->waiting_input : r->waiting_output;
        Require(!waiting);
        waiting = true;

        struct Reset {
            bool& flag;

            ~Reset() { flag = false; }
        } reset{waiting};

        int64_t timeout = c.arguments[input ? 0 : 1].AsLong();
        hal::RealtimeClock elapsed;
        for (;;) {
            Require(run == r && !r->failed);
            int index = input ? TryInput(*r) : TryOutput(c, r);
            if (index != -1 || timeout == 0) return index;
            auto us = static_cast<int64_t>(elapsed.Ticks() / 1000);
            if (timeout > 0 && us >= timeout) return -1;
            auto before = sequence;
            bool shutdown = false;
            Blocking(c, [&] {
                std::unique_lock lock(context.scheduler_mutex);
                auto changed = [&] { return sequence != before || context.scheduler_shutdown; };
                if (timeout < 0)
                    context.scheduler_changed.wait(lock, changed);
                else
                    context.scheduler_changed.wait_for(
                        lock, std::chrono::microseconds(std::min<int64_t>(timeout - us, 1000000)), changed);
                shutdown = context.scheduler_shutdown;
            });
            Require(!shutdown);
        }
    }

    void ReleaseOutput(Call& c) {
        auto r = Started();
        auto i = static_cast<size_t>(c.arguments[0].AsInt());
        Require(i < slots && r->held[i].has_value());
        auto output = std::exchange(r->held[i], std::nullopt);
        Wake();
        if (!c.arguments[1].AsInt() || !output->sample.rgba || output->eos) return;
        video::VideoFrame frame;
        try {
            Blocking(c, [&] { frame = output->sample.rgba(); });
            Require(run == r);
            if (producer) {
                SurfaceStreamFrame image;
                image.width = frame.width;
                image.height = frame.height;
                image.transform = {1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1};
                image.rgba = std::move(frame.rgba8);
                image.timestamp_ns = context.uptime_nanos.load();
                producer->stream->Submit(producer->lease, std::move(image));
            } else if (!window.IsNull() && context.rom_windows) {
                auto id = WindowId{window.Value()};
                if (context.rom_windows->system.Exists(id))
                    context.rom_windows->system.Post(id, std::make_shared<const video::VideoFrame>(std::move(frame)),
                                                     false, true);
            }
        } catch (const std::exception& err) {
            throw dx::VmJavaThrow{stateError, err.what()};
        }
    }
};
}  // namespace

Decl Declare_android_media_MediaCodec_Natives(const Context& context) {
    using namespace media;
    auto b = dx::IntrinsicClassBuilder::Class("Landroid/media/MediaCodec;", "Ljava/lang/Object;");
    Init(b);
    b.DirectMethod(
        "native_setup", "(Ljava/lang/String;ZZ)V",
        [context](Call& c) {
            Require(c.arguments[0].ref.IsValid(), argumentError);
            auto name = c.vm.StringUtf8(c.arguments[0].ref);
            bool encoder = c.arguments[2].AsInt() != 0;
            if (!encoder)
                for (auto& info : video::MediaDecoders())
                    if (name == (c.arguments[1].AsInt() ? info.mime : info.name)) {
                        auto codec = std::make_shared<Codec>(*context);
                        codec->info = info;
                        SetOwner(c, context, codec);
                        return Value::Void();
                    }
            Missing(c, encoder ? "MediaCodec.encoder" : "MediaCodec.decoder." + name);
            throw dx::VmJavaThrow{ioError, "cannot allocate codec " + name};
        },
        privFinal);
    auto release = [context](Call& c) {
        SetOwner(c, context, {});
        return Value::Void();
    };
    b.VirtualMethod("release", "()V", release, pubFinal);
    b.DirectMethod("native_finalize", "()V", release, privFinal);
    auto codec = [context](Call& c) { return Get<Codec>(c, context); };
    b.DirectMethod(
        "native_configure",
        "([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;Landroid/media/MediaCrypto;I)V",
        [codec, context](Call& c) {
            codec(c)->Configure(c, context);
            return Value::Void();
        },
        privFinal);
    b.VirtualMethod(
        "start", "()V",
        [codec](Call& c) {
            codec(c)->Start(c);
            return Value::Void();
        },
        pubFinal);
    b.VirtualMethod(
        "stop", "()V",
        [codec](Call& c) {
            codec(c)->Retire();
            return Value::Void();
        },
        pubFinal);
    b.VirtualMethod(
        "flush", "()V",
        [codec](Call& c) {
            auto owner = codec(c);
            auto old = owner->Started();
            auto next = std::make_shared<Run>(owner->config);
            next->format = old->format;
            next->format_changed = old->format_changed;
            owner->run = std::move(next);
            owner->Wake();
            return Value::Void();
        },
        pubFinal);
    b.VirtualMethod(
        "getName", "()Ljava/lang/String;", [codec](Call& c) { return MakeString(c, codec(c)->info.name); }, pubFinal);
    b.DirectMethod(
        "getBuffers", "(Z)[Ljava/nio/ByteBuffer;",
        [codec](Call& c) {
            auto owner = codec(c);
            owner->Started();
            auto array = NewServiceArray(c.vm, "[Ljava/nio/ByteBuffer;", slots);
            auto& buffers = c.arguments[0].AsInt() ? owner->inputs : owner->outputs;
            for (size_t i = 0; i < slots; ++i)
                c.vm.Model().SetObjectElement(array, static_cast<int>(i), buffers[i]);
            return Value::Ref(array);
        },
        privFinal);
    b.DirectMethod(
        "getOutputFormatNative", "()Ljava/util/Map;",
        [codec](Call& c) {
            auto r = codec(c)->Started();
            Require(!r->format.mime.empty());
            return FormatMap(c.vm, r->format);
        },
        privFinal);
    b.VirtualMethod(
        "queueInputBuffer", "(IIIJI)V",
        [codec](Call& c) {
            codec(c)->Queue(c);
            return Value::Void();
        },
        pubFinal);
    b.VirtualMethod(
        "dequeueInputBuffer", "(J)I", [codec](Call& c) { return Value::Int(codec(c)->Dequeue(c, true)); }, pubFinal);
    b.VirtualMethod(
        "dequeueOutputBuffer", "(Landroid/media/MediaCodec$BufferInfo;J)I",
        [codec](Call& c) { return Value::Int(codec(c)->Dequeue(c, false)); }, pubFinal);
    b.VirtualMethod(
        "releaseOutputBuffer", "(IZ)V",
        [codec](Call& c) {
            codec(c)->ReleaseOutput(c);
            return Value::Void();
        },
        pubFinal);
    b.VirtualMethod(
        "setVideoScalingMode", "(I)V",
        [codec](Call& c) {
            codec(c);
            int mode = c.arguments[0].AsInt();
            Require(mode == 1 || mode == 2, argumentError);
            if (mode == 2) RecordUiDegraded(c.vm, "MediaCodec.scaleCrop");
            return Value::Void();
        },
        pubFinal);
    b.DirectMethod(
        "setParameters", "([Ljava/lang/String;[Ljava/lang/Object;)V",
        [codec](Call& c) {
            codec(c);
            return Value::Void();
        },
        privFinal);
    auto unsupported = [codec](const char* what) {
        return [codec, what](Call& c) -> Value {
            codec(c);
            Missing(c, what);
            throw dx::VmJavaThrow{stateError, what};
        };
    };
    b.VirtualMethod("queueSecureInputBuffer", "(IILandroid/media/MediaCodec$CryptoInfo;JI)V",
                    unsupported("MediaCodec.queueSecureInputBuffer"), pubFinal);
    b.VirtualMethod("createInputSurface", "()Landroid/view/Surface;", unsupported("MediaCodec.createInputSurface"),
                    pubFinal);
    b.VirtualMethod("signalEndOfInputStream", "()V", unsupported("MediaCodec.signalEndOfInputStream"), pubFinal);
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
