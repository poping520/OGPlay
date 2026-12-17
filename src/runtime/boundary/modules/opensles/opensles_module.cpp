#include "runtime/boundary/modules/opensles/opensles_module.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ogplay/audio/pcm_mix.h"
#include "ogplay/audio/encoded_music.h"
#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"
#include "ogplay/memory/address_space.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/core/boundary_binding.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"

namespace ogplay::runtime {
namespace {

constexpr std::uint32_t kSuccess = 0U;
constexpr std::uint32_t kPreconditionsViolated = 1U;
constexpr std::uint32_t kParameterInvalid = 2U;
constexpr std::uint32_t kMemoryFailure = 3U;
constexpr std::uint32_t kBufferInsufficient = 7U;
constexpr std::uint32_t kContentUnsupported = 9U;
constexpr std::uint32_t kFeatureUnsupported = 12U;
constexpr std::uint32_t kObjectUnrealized = 1U;
constexpr std::uint32_t kObjectRealized = 2U;
constexpr std::uint32_t kPlayStopped = 1U;
constexpr std::uint32_t kPlayPaused = 2U;
constexpr std::uint32_t kPlayPlaying = 3U;
constexpr std::uint32_t kTimeUnknown = 0xffffffffU;
constexpr std::uint32_t kObjectIdEngine = 0x1001U;
constexpr std::uint32_t kObjectIdAudioPlayer = 0x1004U;
constexpr std::uint32_t kObjectIdOutputMix = 0x1009U;
constexpr std::uint32_t kLocatorOutputMix = 4U;
constexpr std::uint32_t kLocatorBufferQueue = 6U;
constexpr std::uint32_t kLocatorAndroidFd = 0x800007bcU;
constexpr std::uint32_t kDataFormatMime = 1U;
constexpr std::uint32_t kLocatorAndroidSimpleBufferQueue = 0x800007bdU;
constexpr std::uint32_t kDataFormatPcm = 2U;
constexpr std::uint32_t kByteOrderLittleEndian = 2U;
constexpr std::size_t kObjectStride = 0x40U;
constexpr std::size_t kMaximumObjects = 4096U;
constexpr std::uint32_t kSupportedPlayMask = 0x1fU;
constexpr std::uint32_t kNoPitchCorrection = 0x400U;
constexpr char kSdkExtension[] = "ANDROID_SDK_LEVEL_19";
constexpr std::size_t kPrefetchOffset = 36U;

struct PlayerInterface {
    const char* iid;
    std::size_t offset;
    memory::GuestAddress vtable;
};

constexpr PlayerInterface kPlayerInterfaces[]{
    {"SL_IID_VOLUME", 12U, kOpenSlesVolumeVtable},
    {"SL_IID_ANDROIDCONFIGURATION", 16U, kOpenSlesAndroidConfigurationVtable},
    {"SL_IID_SEEK", 20U, kOpenSlesSeekVtable},
    {"SL_IID_PLAYBACKRATE", 24U, kOpenSlesPlaybackRateVtable},
    {"SL_IID_MUTESOLO", 28U, kOpenSlesMuteSoloVtable},
    {"SL_IID_EFFECTSEND", 32U, kOpenSlesEffectSendVtable},
    {"SL_IID_PREFETCHSTATUS", kPrefetchOffset, kOpenSlesPrefetchStatusVtable},
};

enum class PlayerBackend : std::uint8_t { pcm_queue, encoded_fd };
enum class MediaPhase : std::uint8_t { uninitialized, preparing, ready, failed };

enum class ObjectKind : std::uint8_t { engine, output_mix, audio_player };

[[nodiscard]] std::optional<audio::OpenSlesPlayState> DecodePlayState(const std::uint32_t state) {
    switch (state) {
    case kPlayStopped: return audio::OpenSlesPlayState::stopped;
    case kPlayPaused: return audio::OpenSlesPlayState::paused;
    case kPlayPlaying: return audio::OpenSlesPlayState::playing;
    default: return std::nullopt;
    }
}

// API19 android_audioPlayer_checkSourceSink accepts only SL_SAMPLINGRATE_8 .. SL_SAMPLINGRATE_48.
[[nodiscard]] bool SupportedPcmMilliHz(const std::uint32_t milli_hz) {
    switch (milli_hz) {
    case 8000000U:
    case 11025000U:
    case 12000000U:
    case 16000000U:
    case 22050000U:
    case 24000000U:
    case 32000000U:
    case 44100000U:
    case 48000000U: return true;
    default: return false;
    }
}

[[nodiscard]] std::uint32_t EncodePlayState(const audio::OpenSlesPlayState state) {
    switch (state) {
    case audio::OpenSlesPlayState::stopped: return kPlayStopped;
    case audio::OpenSlesPlayState::paused: return kPlayPaused;
    case audio::OpenSlesPlayState::playing: return kPlayPlaying;
    }
    return kPlayStopped;
}

}  // namespace

class OpenSlesModule::Impl final {
public:
    Impl(BoundaryCallServices& calls, audio::OpenSlesPcmMixer& mixer, const OpenSlesCallbackSink callbacks,
         OpenSlesMediaHooks media, OpenSlesPcmDevice pcm_device)
        : calls_(calls), mixer_(mixer), callbacks_(callbacks), media_(std::move(media)), pcm_device_(pcm_device) {}

    ~Impl() {
        for (const auto& [_, object] : objects_)
            if (object.music) media_.music->Destroy(*object.music);
    }

    void MapGuestObjectArena() {
        calls_.address_space.Map({kOpenSlesObjectArenaBegin, kOpenSlesObjectArenaBytes},
                                 memory::PageProtection::read | memory::PageProtection::write);
    }

    std::vector<audio::OpenSlesConsumedBuffer> MixInto(const std::span<std::int64_t> accumulator,
                                                       const std::uint32_t output_rate) {
        std::vector<audio::OpenSlesPcmMixer::PlayerId> starved;
        auto consumed = mixer_.MixIntoAccumulator(accumulator, output_rate, &starved);
        std::vector<OpenSlesGuestCallback> pending;
        {
            std::scoped_lock lock(mutex_);
            for (auto& [_, object] : objects_) {
                if (object.backend == PlayerBackend::encoded_fd) {
                    PumpMedia(object, pending);
                    continue;
                }
                if (!object.player.has_value()) continue;
                const auto player = *object.player;
                const auto consumed_count = static_cast<std::size_t>(std::count_if(
                    consumed.begin(), consumed.end(), [&](const auto& event) { return event.player == player; }));
                AddQueueCallbacks(pending, object, consumed_count);
                const auto position = mixer_.PositionMillis(player);
                if ((object.play_mask & 0x2U) != 0U && object.marker.has_value() && !object.marker_fired &&
                    object.last_position < *object.marker && position >= *object.marker) {
                    object.marker_fired = true;
                    AddPlayCallback(pending, object, 0x2U);
                }
                if ((object.play_mask & 0x4U) != 0U && object.update_period != 0U &&
                    position / object.update_period > object.last_position / object.update_period) {
                    AddPlayCallback(pending, object, 0x4U);
                }
                if (std::ranges::find(starved, player) != starved.end()) {
                    if (object.play_mask & 1U) AddPlayCallback(pending, object, 1U);
                    if (object.play_mask & 0x10U) AddPlayCallback(pending, object, 0x10U);
                    Prefetch(object, pending, false);
                }
                object.last_position = position;
            }
        }
        DispatchCallbacks(pending);
        return consumed;
    }

    std::vector<audio::OpenSlesConsumedBuffer> Mix(const std::span<std::int16_t> output,
                                                   const std::uint32_t output_rate) {
        std::vector<std::int64_t> accumulator(output.size());
        audio::CopyPcm16IntoAccumulator(output, accumulator);
        auto consumed = MixInto(accumulator, output_rate);
        audio::SaturateStereoPcm16(accumulator, output);
        return consumed;
    }

    [[nodiscard]] bool CallbackCurrent(const std::uint32_t object_key, const std::uint32_t generation) const {
        std::scoped_lock lock(mutex_);
        const auto found = objects_.find(ObjectKey(object_key));
        return found != objects_.end() && found->second.generation == generation;
    }

    std::uint32_t CreateEngine(const A32CallFrame& call) {
        if (call.Argument(0) == 0U) {
            return kParameterInvalid;
        }
        Write32(call.Argument(0), 0U, call.ThreadId());
        if (call.Argument(1) > 16U || (call.Argument(1) != 0U && call.Argument(2) == 0U)) {
            return kParameterInvalid;
        }
        for (std::uint32_t index = 0; index < call.Argument(1); ++index) {
            const auto feature = Read32(call.Argument(2) + index * 8U, call.ThreadId());
            if (feature != 1U && feature != 2U) return kParameterInvalid;
        }
        const auto interfaces = RequestedInterfaces(call.Argument(3), call.Argument(4), call.Argument(5),
                                                    {"SL_IID_OBJECT", "SL_IID_ENGINE"}, call.ThreadId());
        if (!interfaces.has_value()) return kFeatureUnsupported;
        std::scoped_lock lock(mutex_);
        auto& engine = Allocate(ObjectKind::engine, *interfaces, call.ThreadId());
        Write32(call.Argument(0), engine.base.Value(), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t QueryNumEngineInterfaces(const A32CallFrame& call) {
        if (call.Argument(0) == 0U) return kParameterInvalid;
        Write32(call.Argument(0), 2U, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t QueryEngineInterface(const A32CallFrame& call) {
        static constexpr std::array names{"SL_IID_OBJECT", "SL_IID_ENGINE"};
        if (call.Argument(0) >= names.size() || call.Argument(1) == 0U) {
            return kParameterInvalid;
        }
        Write32(call.Argument(1), IidAddress(names[call.Argument(0)]).Value(), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t ObjectRealize(const A32CallFrame& call) {
        if (call.Argument(1) > 1U) return kParameterInvalid;
        std::optional<OpenSlesGuestCallback> callback;
        {
            std::scoped_lock lock(mutex_);
            auto& object = Require(call.Argument(0));
            object.state = kObjectRealized;
            if (call.Argument(1) != 0U && object.object_callback != 0U) {
                callback =
                    MakeCallback(object, object.object_callback,
                                 {object.base.Value(), object.object_context, 2U, kSuccess, kObjectRealized, 0U});
            }
        }
        if (callback.has_value()) callbacks_.Enqueue(*callback);
        return kSuccess;
    }

    std::uint32_t ObjectResume(const A32CallFrame& call) {
        if (call.Argument(1) > 1U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        return Require(call.Argument(0)).state == kObjectRealized ? kSuccess : kPreconditionsViolated;
    }

    std::uint32_t ObjectGetState(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        Write32(call.Argument(1), Require(call.Argument(0)).state, call.ThreadId());
        return kSuccess;
    }

    void LogFailure(const A32CallFrame& call, std::string_view method, std::uint32_t result) const {
        if (!calls_.logger) return;
        const auto iid =
            method == "$Object.GetInterface" ? IidName(memory::GuestAddress{call.Argument(1)}).value_or("unknown") : "";
        calls_.logger->Write(base::LogLevel::warn, "runtime.opensles", std::string(method) + " failed",
                             {.guest_thread = call.ThreadId()},
                             {{"method", std::string(method)},
                              {"result", std::uint64_t{result}},
                              {"guest_lr", base::GuestAddress{call.LinkRegister()}},
                              {"iid", iid}});
    }

    std::uint32_t ObjectGetInterface(const A32CallFrame& call) {
        if (call.Argument(2) != 0U) Write32(call.Argument(2), 0U, call.ThreadId());
        if (call.Argument(1) == 0U || call.Argument(2) == 0U) {
            return kParameterInvalid;
        }
        std::scoped_lock lock(mutex_);
        auto& object = Require(call.Argument(0));
        const auto iid = IidName(memory::GuestAddress{call.Argument(1)});
        if (!iid.has_value() || !object.interfaces.contains(*iid)) {
            return kFeatureUnsupported;
        }
        // AOSP declares AndroidConfiguration EXPLICIT_PREREALIZE. Stream type
        // must be selected before Realize creates the playback transport.
        if (object.state != kObjectRealized && *iid != "SL_IID_ANDROIDCONFIGURATION") {
            return kPreconditionsViolated;
        }
        // An FD handle obtained before the channel count is known remains usable for GetNumChannels.
        if (*iid == "SL_IID_MUTESOLO" && object.channels == 1U) return kFeatureUnsupported;
        Write32(call.Argument(2), InterfaceHandle(object, *iid).Value(), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t ObjectRegisterCallback(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = Require(call.Argument(0));
        object.object_callback = call.Argument(1);
        object.object_context = call.Argument(2);
        return kSuccess;
    }

    std::uint32_t ObjectAbortAsync(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(Require(call.Argument(0)));
        return kSuccess;
    }

    std::uint32_t ObjectDestroy(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        const auto key = ObjectKey(call.Argument(0));
        if (!objects_.contains(key)) {
            throw std::runtime_error("stale OpenSL object handle");
        }
        std::vector<std::uint32_t> doomed;
        const auto walk = [&](auto&& self, const std::uint32_t node) -> void {
            for (const auto& [child_key, child] : objects_) {
                if (child.parent == node) self(self, child_key);
            }
            doomed.push_back(node);
        };
        walk(walk, key);
        for (const auto child_key : doomed) {
            const auto child = objects_.find(child_key);
            if (child == objects_.end()) continue;
            if (child->second.music) media_.music->Destroy(*child->second.music);
            if (child->second.player.has_value()) {
                mixer_.DestroyPlayer(*child->second.player);
            }
            AdvanceGeneration(child->second);
            std::array<std::byte, kObjectStride> zero{};
            calls_.address_space.Write(child->second.base, zero, call.ThreadId());
            const auto offset = child->second.base.Value() - kOpenSlesObjectArenaBegin.Value();
            free_offsets_.push_back(offset);
            objects_.erase(child);
        }
        return kSuccess;
    }

    std::uint32_t ObjectSetPriority(const A32CallFrame& call) {
        if (call.Argument(2) > 1U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = Require(call.Argument(0));
        object.priority = std::bit_cast<std::int32_t>(call.Argument(1));
        object.preemptable = call.Argument(2) != 0U;
        return kSuccess;
    }

    std::uint32_t ObjectGetPriority(const A32CallFrame& call) {
        if (call.Argument(1) == 0U || call.Argument(2) == 0U) {
            return kParameterInvalid;
        }
        std::scoped_lock lock(mutex_);
        const auto& object = Require(call.Argument(0));
        Write32(call.Argument(1), std::bit_cast<std::uint32_t>(object.priority), call.ThreadId());
        Write32(call.Argument(2), object.preemptable ? 1U : 0U, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t ObjectSetLossOfControl(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(Require(call.Argument(0)));
        return call.Argument(1) == 0U && call.Argument(3) <= 1U ? kSuccess : kFeatureUnsupported;
    }

    std::uint32_t EngineCreateOutputMix(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        Write32(call.Argument(1), 0U, call.ThreadId());
        const auto interfaces = RequestedInterfaces(call.Argument(2), call.Argument(3), call.Argument(4),
                                                    {"SL_IID_OBJECT"}, call.ThreadId());
        if (!interfaces.has_value()) return kFeatureUnsupported;
        std::scoped_lock lock(mutex_);
        const auto& engine = RequireKind(call.Argument(0), ObjectKind::engine);
        if (engine.state != kObjectRealized) return kPreconditionsViolated;
        auto& mix = Allocate(ObjectKind::output_mix, *interfaces, call.ThreadId());
        mix.parent = engine.base.Value();
        Write32(call.Argument(1), mix.base.Value(), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t EngineCreateAudioPlayer(const A32CallFrame& call) {
        if (call.Argument(1) == 0U || call.Argument(2) == 0U || call.Argument(3) == 0U) {
            return kParameterInvalid;
        }
        Write32(call.Argument(1), 0U, call.ThreadId());
        if (call.Argument(4) && (!call.Argument(5) || !call.Argument(6))) return kParameterInvalid;
        for (std::uint32_t i = 0; i < std::min(call.Argument(4), 64U); ++i)
            if (!Read32(call.Argument(5) + i * 4U, call.ThreadId())) return kParameterInvalid;
        const auto source_locator = Read32(call.Argument(2), call.ThreadId());
        const auto source_format = Read32(call.Argument(2) + 4U, call.ThreadId());
        const auto sink_locator = Read32(call.Argument(3), call.ThreadId());
        if (source_locator == 0U || source_format == 0U || sink_locator == 0U) {
            return kParameterInvalid;
        }
        const auto locator_type = Read32(source_locator, call.ThreadId());
        if (locator_type == kLocatorAndroidFd) return CreateFdPlayer(call, source_locator, source_format, sink_locator);
        if (locator_type != kLocatorBufferQueue && locator_type != kLocatorAndroidSimpleBufferQueue) {
            return kContentUnsupported;
        }
        const auto capacity = Read32(source_locator + 4U, call.ThreadId());
        if (capacity == 0U || capacity > 255U) return kParameterInvalid;
        if (Read32(source_format, call.ThreadId()) != kDataFormatPcm) {
            return kContentUnsupported;
        }
        const auto channels = Read32(source_format + 4U, call.ThreadId());
        const auto milli_hz = Read32(source_format + 8U, call.ThreadId());
        const auto bits = Read32(source_format + 12U, call.ThreadId());
        const auto container = Read32(source_format + 16U, call.ThreadId());
        const auto endian = Read32(source_format + 24U, call.ThreadId());
        const auto channel_mask = Read32(source_format + 20U, call.ThreadId());
        if ((channels != 1U && channels != 2U) || (bits != 8U && bits != 16U) || container != bits ||
            !SupportedPcmMilliHz(milli_hz) || (bits == 16U && endian != kByteOrderLittleEndian)) {
            return kContentUnsupported;
        }
        if (channel_mask != 0U) {
            const auto expected = channels == 1U ? 0x4U : 0x3U;
            const auto mono_left = channels == 1U && channel_mask == 0x1U;
            if (channel_mask != expected && !mono_left) {
                return kContentUnsupported;
            }
        }
        if (Read32(sink_locator, call.ThreadId()) != kLocatorOutputMix) {
            return kContentUnsupported;
        }
        const auto mix_handle = Read32(sink_locator + 4U, call.ThreadId());
        const auto interfaces = PlayerRequests(call, true, channels);
        if (!interfaces.has_value()) return kFeatureUnsupported;
        auto exposed = *interfaces;
        // AOSP MPH_to_AudioPlayer aliases ANDROIDSIMPLEBUFFERQUEUE to the
        // BUFFERQUEUE slot: either IID reaches the same queue interface.
        exposed.insert("SL_IID_BUFFERQUEUE");
        exposed.insert("SL_IID_ANDROIDSIMPLEBUFFERQUEUE");
        std::scoped_lock lock(mutex_);
        const auto& engine = RequireKind(call.Argument(0), ObjectKind::engine);
        const auto& mix = RequireKind(mix_handle, ObjectKind::output_mix);
        if (engine.state != kObjectRealized || mix.state != kObjectRealized) {
            return kPreconditionsViolated;
        }
        const audio::OpenSlesPcmFormat format{milli_hz / 1000U, static_cast<std::uint8_t>(channels),
                                              static_cast<std::uint8_t>(bits)};
        if (pcm_device_.output_buffer_frames == 0U || pcm_device_.output_sample_rate == 0U)
            return kPreconditionsViolated;
        const auto prefetch_frames = pcm_device_.PrefetchFrames(format.sample_rate);
        const auto player_id = mixer_.CreatePlayer(format, static_cast<std::uint8_t>(capacity));
        try {
            mixer_.SetPrefetchFrames(player_id, prefetch_frames);
            auto& player = Allocate(ObjectKind::audio_player, exposed, call.ThreadId());
            player.player = player_id;
            player.sample_rate = format.sample_rate;
            player.channels = format.channels;
            player.queue_capacity = capacity;
            player.parent = mix.base.Value();
            Write32(call.Argument(1), player.base.Value(), call.ThreadId());
        } catch (...) {
            mixer_.DestroyPlayer(player_id);
            throw;
        }
        return kSuccess;
    }

    std::uint32_t EngineQueryNumInterfaces(const A32CallFrame& call) {
        if (call.Argument(2) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        static_cast<void>(RequireKind(call.Argument(0), ObjectKind::engine));
        const auto names = ObjectInterfaces(call.Argument(1));
        if (names.empty()) return kParameterInvalid;
        Write32(call.Argument(2), static_cast<std::uint32_t>(names.size()), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t AndroidConfigurationSet(const A32CallFrame& call) {
        const auto key = call.CString(1);
        const auto value = call.Pointer<std::uint32_t>(2);
        const auto size = call.Argument(3);
        if (key.IsNull() || value.IsNull() || size == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        if (!StringEquals(key, "androidPlaybackStreamType", call.ThreadId())) return kParameterInvalid;
        if (size < sizeof(std::uint32_t)) return kBufferInsufficient;
        if (object.state != kObjectUnrealized) return kPreconditionsViolated;
        const auto stream = Read32(value.Address().Value(), call.ThreadId());
        if (stream > 5U) return kParameterInvalid;
        if (object.music)
            media_.music->SetAudioStream(*object.music, static_cast<std::int32_t>(stream));
        else
            mixer_.SetAudioStream(*object.player, static_cast<std::int32_t>(stream));
        object.audio_stream = stream;
        return kSuccess;
    }

    std::uint32_t AndroidConfigurationGet(const A32CallFrame& call) {
        const auto key = call.CString(1);
        const auto size = call.Pointer<std::uint32_t>(2);
        const auto value = call.Pointer<std::uint32_t>(3);
        if (key.IsNull() || size.IsNull()) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        if (!StringEquals(key, "androidPlaybackStreamType", call.ThreadId())) return kParameterInvalid;
        const auto capacity = Read32(size.Address().Value(), call.ThreadId());
        Write32(size.Address().Value(), sizeof(std::uint32_t), call.ThreadId());
        if (value.IsNull()) return kSuccess;
        if (capacity < sizeof(std::uint32_t)) return kBufferInsufficient;
        Write32(value.Address().Value(), object.audio_stream, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t EngineQueryInterface(const A32CallFrame& call) {
        if (call.Argument(3) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        static_cast<void>(RequireKind(call.Argument(0), ObjectKind::engine));
        const auto names = ObjectInterfaces(call.Argument(1));
        if (call.Argument(2) >= names.size()) return kParameterInvalid;
        Write32(call.Argument(3), IidAddress(names[call.Argument(2)]).Value(), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t EngineQueryNumExtensions(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        static_cast<void>(RequireKind(call.Argument(0), ObjectKind::engine));
        Write32(call.Argument(1), 1U, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t EngineQueryExtension(const A32CallFrame& call) {
        if (!call.Argument(3)) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        RequireKind(call.Argument(0), ObjectKind::engine);
        const memory::GuestAddress length{call.Argument(3)};
        if (call.Argument(1) != 0U) {
            Write16(length, 0, call.ThreadId());
            return kParameterInvalid;
        }
        auto result = kSuccess;
        if (call.Argument(2)) {
            std::int16_t capacity{};
            calls_.address_space.Read(length, std::as_writable_bytes(std::span{&capacity, 1}), call.ThreadId());
            if (capacity < static_cast<int>(sizeof(kSdkExtension))) result = kBufferInsufficient;
            if (capacity > 0) {
                std::array<char, sizeof(kSdkExtension)> bytes{};
                const auto size = std::min(static_cast<std::size_t>(capacity), bytes.size());
                std::copy_n(kSdkExtension, size - 1, bytes.begin());
                calls_.address_space.Write(memory::GuestAddress{call.Argument(2)},
                                           std::as_bytes(std::span(bytes).first(size)), call.ThreadId());
            }
        }
        Write16(length, sizeof(kSdkExtension), call.ThreadId());
        return result;
    }

    std::uint32_t EngineIsExtensionSupported(const A32CallFrame& call) {
        if (!call.Argument(2)) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        RequireKind(call.Argument(0), ObjectKind::engine);
        const bool supported = call.Argument(1) && StringEquals(call.CString(1), kSdkExtension, call.ThreadId());
        Write32(call.Argument(2), supported, call.ThreadId());
        return call.Argument(1) ? kSuccess : kParameterInvalid;
    }

    std::uint32_t OutputMixGetDevices(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        static_cast<void>(RequireKind(call.Argument(0), ObjectKind::output_mix));
        if (call.Argument(2) != 0U) {
            if (std::bit_cast<std::int32_t>(Read32(call.Argument(1), call.ThreadId())) < 1) {
                Write32(call.Argument(1), 1U, call.ThreadId());
                return kBufferInsufficient;
            }
            Write32(call.Argument(2), 0xfffffffeU, call.ThreadId());
        }
        Write32(call.Argument(1), 1U, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t OutputMixRegisterCallback(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = RequireKind(call.Argument(0), ObjectKind::output_mix);
        object.mix_callback = call.Argument(1);
        object.mix_context = call.Argument(2);
        return kSuccess;
    }

    std::uint32_t OutputMixReRoute(const A32CallFrame& call) {
        if (call.Argument(1) != 1U || call.Argument(2) == 0U) {
            return kParameterInvalid;
        }
        std::scoped_lock lock(mutex_);
        static_cast<void>(RequireKind(call.Argument(0), ObjectKind::output_mix));
        return Read32(call.Argument(2), call.ThreadId()) == 0xfffffffeU ? kSuccess : kParameterInvalid;
    }

    std::uint32_t PlaySetState(const A32CallFrame& call) {
        const auto state = DecodePlayState(call.Argument(1));
        if (!state.has_value()) return kParameterInvalid;
        std::vector<OpenSlesGuestCallback> pending;
        {
            std::scoped_lock lock(mutex_);
            auto& object = RequirePlayer(call.Argument(0));
            if (object.state != kObjectRealized) return kPreconditionsViolated;
            if (object.backend == PlayerBackend::encoded_fd) {
                object.play_state = call.Argument(1);
                if (object.play_state == kPlayStopped) {
                    media_.music->Stop(*object.music);
                    object.pending_seek = 0U;
                    object.last_position = 0U;
                    object.marker_fired = false;
                } else {
                    if (object.phase == MediaPhase::uninitialized) {
                        BeginMediaPrepare(object, call);
                        if (object.phase == MediaPhase::failed) Prefetch(object, pending, false, true);
                    }
                    if (object.play_state == kPlayPaused)
                        media_.music->Pause(*object.music);
                    else if (object.phase == MediaPhase::ready)
                        StartMedia(object);
                }
            } else {
                mixer_.SetPlayState(*object.player, *state);
                TopUpQueue(object, pending);
            }
        }
        DispatchCallbacks(pending);
        return kSuccess;
    }

    std::uint32_t PlayGetState(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        Write32(call.Argument(1), object.music ? object.play_state : EncodePlayState(mixer_.PlayState(*object.player)),
                call.ThreadId());
        return kSuccess;
    }

    std::uint32_t PlayGetDuration(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        const auto duration = object.music && object.phase == MediaPhase::ready
                                  ? static_cast<std::uint32_t>(media_.music->DurationMs(*object.music))
                                  : kTimeUnknown;
        Write32(call.Argument(1), duration, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t PlayGetPosition(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        Write32(call.Argument(1), Position(object), call.ThreadId());
        return kSuccess;
    }

    std::uint32_t PlayRegisterCallback(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        AdvanceGeneration(object);
        object.play_callback = call.Argument(1);
        object.play_context = call.Argument(2);
        return kSuccess;
    }

    std::uint32_t PlaySetMask(const A32CallFrame& call) {
        if ((call.Argument(1) & ~kSupportedPlayMask) != 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        RequirePlayer(call.Argument(0)).play_mask = call.Argument(1);
        return kSuccess;
    }

    std::uint32_t PlayGetMask(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.play_mask; });
    }

    std::uint32_t PlaySetMarker(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.marker = call.Argument(1);
        object.marker_fired = false;
        return kSuccess;
    }

    std::uint32_t PlayClearMarker(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        RequirePlayer(call.Argument(0)).marker.reset();
        return kSuccess;
    }

    std::uint32_t PlayGetMarker(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.marker.value_or(kTimeUnknown); });
    }

    std::uint32_t PlaySetUpdatePeriod(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        RequirePlayer(call.Argument(0)).update_period = call.Argument(1);
        return kSuccess;
    }

    std::uint32_t PlayGetUpdatePeriod(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.update_period; });
    }

    std::uint32_t BufferQueueEnqueue(const A32CallFrame& call) {
        if (call.Argument(1) == 0U || call.Argument(2) == 0U) {
            return kParameterInvalid;
        }
        if (call.Argument(2) > audio::OpenSlesPcmMixer::kMaximumBufferBytes) {
            return kMemoryFailure;
        }
        std::vector<OpenSlesGuestCallback> pending;
        {
            std::scoped_lock lock(mutex_);
            auto& object = RequirePlayer(call.Argument(0));
            if (object.state != kObjectRealized) return kPreconditionsViolated;
            const auto count = mixer_.QueueState(*object.player).count;
            if (count >= object.queue_capacity) {
                return kBufferInsufficient;
            }
            std::vector<std::byte> bytes(call.Argument(2));
            calls_.address_space.Read(memory::GuestAddress{call.Argument(1)}, bytes, call.ThreadId());
            try {
                if (!mixer_.Enqueue(*object.player, bytes)) return kBufferInsufficient;
                // Android IBufferQueue.Enqueue raises ATTR_BQ_ENQUEUE only on the first buffer while playing.
                if (!count && !object.prefetched &&
                    mixer_.PlayState(*object.player) == audio::OpenSlesPlayState::playing)
                    Prefetch(object, pending, true);
                TopUpQueue(object, pending);
            } catch (const std::invalid_argument&) {
                return kParameterInvalid;
            } catch (const std::length_error&) {
                return kMemoryFailure;
            }
        }
        DispatchCallbacks(pending);
        return kSuccess;
    }

    std::uint32_t BufferQueueClear(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        AdvanceGeneration(object);
        mixer_.Clear(*object.player);
        return kSuccess;
    }

    std::uint32_t BufferQueueGetState(const A32CallFrame& call) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        const auto state = mixer_.QueueState(*object.player);
        Write32(call.Argument(1), state.count, call.ThreadId());
        Write32(call.Argument(1) + 4U, state.play_index, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t BufferQueueRegisterCallback(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        AdvanceGeneration(object);
        object.queue_callback = call.Argument(1);
        object.queue_context = call.Argument(2);
        return kSuccess;
    }

    std::uint32_t VolumeSetLevel(const A32CallFrame& call) {
        const auto value = static_cast<std::int16_t>(call.Argument(1));
        if (value > 0) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.volume.millibel = value;
        UpdateVolume(object);
        return kSuccess;
    }

    std::uint32_t VolumeSetMute(const A32CallFrame& call) {
        const bool value = call.Argument(1) != 0;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.volume.mute = value;
        UpdateVolume(object);
        return kSuccess;
    }

    std::uint32_t VolumeEnableStereo(const A32CallFrame& call) {
        const bool value = call.Argument(1) != 0;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.volume.stereo_enabled = value;
        UpdateVolume(object);
        return kSuccess;
    }

    std::uint32_t VolumeSetStereo(const A32CallFrame& call) {
        const auto value = static_cast<std::int16_t>(call.Argument(1));
        if (value < -1000 || value > 1000) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.volume.stereo_position = value;
        UpdateVolume(object);
        return kSuccess;
    }

    std::uint32_t EffectSendSetDirectLevel(const A32CallFrame& call) {
        const auto value = static_cast<std::int16_t>(call.Argument(1));
        if (value > 0) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.volume.direct_level = value;
        UpdateVolume(object);
        return kSuccess;
    }

    std::uint32_t VolumeGetLevel(const A32CallFrame& call) {
        return WritePlayer16(call, [](const Object& object) { return object.volume.millibel; });
    }

    std::uint32_t VolumeGetMaxLevel(const A32CallFrame& call) {
        return WritePlayer16(call, [](const Object&) { return std::int16_t{}; });
    }

    std::uint32_t VolumeGetMute(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.volume.mute; });
    }

    std::uint32_t VolumeIsStereoEnabled(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.volume.stereo_enabled; });
    }

    std::uint32_t VolumeGetStereo(const A32CallFrame& call) {
        return WritePlayer16(call, [](const Object& object) { return object.volume.stereo_position; });
    }

    std::uint32_t EffectSendGetDirectLevel(const A32CallFrame& call) {
        return WritePlayer16(call, [](const Object& object) { return object.volume.direct_level; });
    }

    // This OutputMix exposes no auxiliary effect interface, so no effect handle is valid.
    std::uint32_t EffectSendEnableEffectSend(const A32CallFrame&) { return kParameterInvalid; }

    std::uint32_t EffectSendSetSendLevel(const A32CallFrame&) { return kParameterInvalid; }

    std::uint32_t EffectSendGetSendLevel(const A32CallFrame&) { return kParameterInvalid; }

    std::uint32_t EffectSendIsEnabled(const A32CallFrame& call) {
        if (call.Argument(2)) Write32(call.Argument(2), 0U, call.ThreadId());
        return kParameterInvalid;
    }

    std::uint32_t PlaybackRateSetRate(const A32CallFrame& call) {
        const auto rate = static_cast<std::int16_t>(call.Argument(1));
        if (rate < 500 || rate > 2000) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.rate = rate;
        if (object.music)
            media_.music->SetPlaybackRate(*object.music, rate / 1000.0);
        else
            mixer_.SetPlaybackRate(*object.player, rate / 1000.0F);
        return kSuccess;
    }

    std::uint32_t PlaybackRateGetRate(const A32CallFrame& call) {
        return WritePlayer16(call, [](const Object& object) { return object.rate; });
    }

    std::uint32_t PlaybackRateSetPropertyConstraints(const A32CallFrame& call) {
        const auto constraints = call.Argument(1);
        if (constraints & ~0xf00U) return kParameterInvalid;
        if (!(constraints & kNoPitchCorrection)) return kFeatureUnsupported;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.rate_properties = constraints;
        return kSuccess;
    }

    std::uint32_t PlaybackRateGetProperties(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.rate_properties; });
    }

    std::uint32_t PlaybackRateGetCapabilitiesOfRate(const A32CallFrame& call) {
        if (!call.Argument(2)) return kParameterInvalid;
        const auto rate = static_cast<std::int16_t>(call.Argument(1));
        const bool valid = rate >= 500 && rate <= 2000;
        Write32(call.Argument(2), valid ? kNoPitchCorrection : 0U, call.ThreadId());
        return valid ? kSuccess : kParameterInvalid;
    }

    std::uint32_t PlaybackRateGetRateRange(const A32CallFrame& call) {
        if (static_cast<std::uint8_t>(call.Argument(1)) || !call.Argument(2) || !call.Argument(3) ||
            !call.Argument(4) || !call.Argument(5))
            return kParameterInvalid;
        Write16(memory::GuestAddress{call.Argument(2)}, 500, call.ThreadId());
        Write16(memory::GuestAddress{call.Argument(3)}, 2000, call.ThreadId());
        Write16(memory::GuestAddress{call.Argument(4)}, 0, call.ThreadId());
        Write32(call.Argument(5), kNoPitchCorrection, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t ChannelControl(const A32CallFrame& call, bool solo, bool set) {
        if (!set && !call.Argument(2)) return kParameterInvalid;
        const auto channel = static_cast<std::uint8_t>(call.Argument(1));
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        if (object.channels <= 1 || channel >= object.channels) {
            if (!set) Write32(call.Argument(2), 0U, call.ThreadId());
            return object.channels <= 1 ? kFeatureUnsupported : kParameterInvalid;
        }
        auto& mask = solo ? object.volume.solo_mask : object.volume.mute_mask;
        const auto bit = 1U << channel;
        if (set) {
            mask = static_cast<std::uint8_t>(call.Argument(2) ? mask | bit : mask & ~bit);
            UpdateVolume(object);
        } else
            Write32(call.Argument(2), (mask & bit) != 0, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t MuteSoloSetChannelMute(const A32CallFrame& call) { return ChannelControl(call, false, true); }

    std::uint32_t MuteSoloGetChannelMute(const A32CallFrame& call) { return ChannelControl(call, false, false); }

    std::uint32_t MuteSoloSetChannelSolo(const A32CallFrame& call) { return ChannelControl(call, true, true); }

    std::uint32_t MuteSoloGetChannelSolo(const A32CallFrame& call) { return ChannelControl(call, true, false); }

    std::uint32_t MuteSoloGetNumChannels(const A32CallFrame& call) {
        if (!call.Argument(1)) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        calls_.address_space.Write(memory::GuestAddress{call.Argument(1)},
                                   std::array{static_cast<std::byte>(object.channels)}, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t PrefetchStatusGetPrefetchStatus(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.prefetched ? 2U : 1U; });
    }

    std::uint32_t PrefetchStatusGetFillLevel(const A32CallFrame& call) {
        return WritePlayer16(
            call, [](const Object& object) { return static_cast<std::int16_t>(object.prefetched ? 1000 : 0); });
    }

    std::uint32_t PrefetchStatusRegisterCallback(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        AdvanceGeneration(object);
        object.prefetch_callback = call.Argument(1);
        object.prefetch_context = call.Argument(2);
        return kSuccess;
    }

    std::uint32_t PrefetchStatusSetCallbackEventsMask(const A32CallFrame& call) {
        if (call.Argument(1) & ~3U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.prefetch_mask = call.Argument(1);
        return kSuccess;
    }

    std::uint32_t PrefetchStatusGetCallbackEventsMask(const A32CallFrame& call) {
        return WritePlayer32(call, [](const Object& object) { return object.prefetch_mask; });
    }

    std::uint32_t PrefetchStatusSetFillUpdatePeriod(const A32CallFrame& call) {
        const auto period = static_cast<std::int16_t>(call.Argument(1));
        if (!period) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        object.fill_period = period;
        return kSuccess;
    }

    std::uint32_t PrefetchStatusGetFillUpdatePeriod(const A32CallFrame& call) {
        return WritePlayer16(call, [](const Object& object) { return object.fill_period; });
    }

    std::uint32_t SeekSetPosition(const A32CallFrame& call) {
        if (call.Argument(2) != 1U && call.Argument(2) != 2U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        if (!object.music) return kFeatureUnsupported;
        // ISeek reserves UNKNOWN for "no pending seek".
        object.pending_seek = std::min(call.Argument(1), kTimeUnknown - 1U);
        ApplyMediaSeek(object);
        return kSuccess;
    }

    std::uint32_t SeekSetLoop(const A32CallFrame& call) {
        if (call.Argument(2) >= call.Argument(3)) return kParameterInvalid;
        if (call.Argument(2) != 0U && call.Argument(3) != kTimeUnknown) return kFeatureUnsupported;
        std::scoped_lock lock(mutex_);
        auto& object = RequirePlayer(call.Argument(0));
        if (!object.music) return kFeatureUnsupported;
        object.looping = call.Argument(1) != 0U;
        media_.music->SetLooping(*object.music, object.looping);
        return kSuccess;
    }

    std::uint32_t SeekGetLoop(const A32CallFrame& call) {
        if (call.Argument(1) == 0U || call.Argument(2) == 0U || call.Argument(3) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        Write32(call.Argument(1), object.looping ? 1U : 0U, call.ThreadId());
        Write32(call.Argument(2), 0U, call.ThreadId());
        Write32(call.Argument(3), kTimeUnknown, call.ThreadId());
        return kSuccess;
    }

    std::uint32_t Unsupported(const A32CallFrame& call) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(Require(call.Argument(0)));
        return kFeatureUnsupported;
    }

    std::uint32_t EngineCreateLED(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreateVibra(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreateAudioRecorder(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreateMidi(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreateListener(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreate3DGroup(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreateMetadataExtractor(const A32CallFrame& call) { return Unsupported(call); }

    std::uint32_t EngineCreateExtensionObject(const A32CallFrame& call) { return Unsupported(call); }


private:
    struct Object final {
        ObjectKind kind{};
        memory::GuestAddress base{};
        std::uint32_t state{kObjectUnrealized};
        std::set<std::string> interfaces;
        PlayerBackend backend{PlayerBackend::pcm_queue};
        std::optional<std::uint32_t> music;
        MediaPhase phase{MediaPhase::uninitialized};
        std::int32_t fd{};
        std::uint64_t fd_offset{}, fd_length{};
        std::string mime;
        std::uint32_t container{};
        std::uint32_t play_state{kPlayStopped};
        std::optional<std::uint32_t> pending_seek;
        bool looping{};
        std::uint64_t prepare_thread{};
        std::uint32_t prepare_lr{};
        std::optional<audio::OpenSlesPcmMixer::PlayerId> player;
        std::uint32_t sample_rate{};
        std::uint32_t queue_capacity{};
        std::int32_t priority{};
        bool preemptable{};
        std::uint32_t object_callback{};
        std::uint32_t object_context{};
        std::uint32_t play_callback{};
        std::uint32_t play_context{};
        std::uint32_t play_mask{};
        std::optional<std::uint32_t> marker;
        std::uint32_t update_period{1000U};
        std::uint32_t queue_callback{};
        std::uint32_t queue_context{};
        std::uint32_t mix_callback{};
        std::uint32_t mix_context{};
        audio::OpenSlesVolume volume;
        std::uint8_t channels{};
        std::int16_t rate{1000};
        std::uint32_t rate_properties{kNoPitchCorrection};
        bool prefetched{};
        std::int16_t fill_period{100};
        std::uint32_t prefetch_callback{}, prefetch_context{}, prefetch_mask{};
        bool marker_fired{};
        std::uint32_t last_position{};
        std::uint32_t generation{};
        std::uint32_t parent{};
        std::uint32_t audio_stream{3U};
    };

    std::uint32_t CreateFdPlayer(const A32CallFrame& call, const std::uint32_t locator, const std::uint32_t format,
                                 const std::uint32_t sink) {
        if (Read32(format, call.ThreadId()) != kDataFormatMime || Read32(sink, call.ThreadId()) != kLocatorOutputMix)
            return kContentUnsupported;
        const auto fd = std::bit_cast<std::int32_t>(Read32(locator + 4U, call.ThreadId()));
        if (fd < 0) return kParameterInvalid;
        const auto offset = Read64(memory::GuestAddress{locator}.Add(8U), call.ThreadId());
        const auto length = Read64(memory::GuestAddress{locator}.Add(16U), call.ThreadId());
        const auto mime_pointer = memory::GuestAddress{Read32(format + 4U, call.ThreadId())};
        const auto mime = mime_pointer.Value() == 0U ? std::string{} : ReadString(mime_pointer, call.ThreadId());
        const auto container = Read32(format + 8U, call.ThreadId());
        const auto interfaces = PlayerRequests(call, false, 0);
        if (!interfaces) return kFeatureUnsupported;
        if (!media_.music || !media_.capture_fd) {
            if (calls_.logger)
                calls_.logger->Write(base::LogLevel::warn, "runtime.opensles", "encoded FD media service unavailable",
                                     {.guest_thread = call.ThreadId()},
                                     {{"method", std::string("$Engine.CreateAudioPlayer")},
                                      {"result", std::uint64_t{kContentUnsupported}}});
            return kContentUnsupported;
        }
        std::scoped_lock lock(mutex_);
        const auto& engine = RequireKind(call.Argument(0), ObjectKind::engine);
        const auto& mix = RequireKind(Read32(sink + 4U, call.ThreadId()), ObjectKind::output_mix);
        if (engine.state != kObjectRealized || mix.state != kObjectRealized) return kPreconditionsViolated;
        const auto music = media_.music->Create();
        try {
            auto& object = Allocate(ObjectKind::audio_player, *interfaces, call.ThreadId());
            object.backend = PlayerBackend::encoded_fd;
            object.music = music;
            object.fd = fd;
            object.fd_offset = offset;
            object.fd_length = length;
            object.mime = mime;
            object.container = container;
            object.parent = mix.base.Value();
            Write32(call.Argument(1), object.base.Value(), call.ThreadId());
            MediaLog(object, "created");
        } catch (...) {
            media_.music->Destroy(music);
            throw;
        }
        return kSuccess;
    }

    std::uint64_t Read64(const memory::GuestAddress address, const std::uint64_t thread) const {
        return Read32(address.Value(), thread) | (std::uint64_t{Read32(address.Add(4U).Value(), thread)} << 32U);
    }

    std::string ReadString(const memory::GuestAddress address, const std::uint64_t thread) const {
        std::string result;
        for (std::size_t i = 0; i < 65536U; ++i) {
            std::array<std::byte, 1> byte{};
            calls_.address_space.Read(address.Add(i), byte, thread);
            if (byte[0] == std::byte{}) return result;
            result.push_back(static_cast<char>(byte[0]));
        }
        throw std::length_error("OpenSL MIME string exceeds boundary limit");
    }

    void MediaLog(const Object& object, const std::string& status) const {
        if (calls_.logger)
            calls_.logger->Write(base::LogLevel::info, "runtime.opensles.media", status,
                                 {.guest_thread = object.prepare_thread},
                                 {{"object", base::GuestAddress{object.base.Value()}},
                                  {"fd", std::int64_t{object.fd}},
                                  {"offset", object.fd_offset},
                                  {"length", object.fd_length}});
    }

    void MediaFailure(Object& object, const std::string& reason,
                      std::optional<audio::AudioDecodeFailure> failure = std::nullopt) {
        object.phase = MediaPhase::failed;
        media_.music->Pause(*object.music);
        if (!failure) failure = media_.music->PrepareFailure(*object.music);
        if (calls_.ledger)
            calls_.ledger->RecordUnimplemented(failure && !failure->codec.empty()
                                                   ? "android.media.audio_codec." + failure->codec
                                                   : "android.media.audio_container.unknown",
                                               object.prepare_lr);
        if (calls_.logger)
            calls_.logger->Write(base::LogLevel::warn, "runtime.opensles", reason,
                                 {.guest_thread = object.prepare_thread},
                                 {{"method", std::string("$Play.SetPlayState")},
                                  {"result", std::uint64_t{kContentUnsupported}},
                                  {"guest_lr", base::GuestAddress{object.prepare_lr}},
                                  {"object", base::GuestAddress{object.base.Value()}}});
    }

    void BeginMediaPrepare(Object& object, const A32CallFrame& call) {
        object.prepare_thread = call.ThreadId();
        object.prepare_lr = call.LinkRegister();
        if (object.fd_length > std::uint64_t{std::numeric_limits<std::int64_t>::max()} &&
            object.fd_length != std::numeric_limits<std::uint64_t>::max()) {
            MediaFailure(object, "encoded FD length is negative");
            return;
        }
        std::string error;
        // GenericPlayer saves the fd at Realize; LocAVPlayer::onPrepare first
        // hands it to MediaPlayerService, where Binder would dup it (API19).
        auto source = media_.capture_fd(object.fd, object.fd_offset, object.fd_length, error);
        if (!source) {
            MediaFailure(object, error);
            return;
        }
        if (!media_.music->SetSource(*object.music, std::move(source))) {
            MediaFailure(object, "encoded FD source budget exceeded");
            return;
        }
        UpdateVolume(object);
        media_.music->SetPlaybackRate(*object.music, object.rate / 1000.0);
        media_.music->SetLooping(*object.music, object.looping);
        if (!media_.music->BeginPrepare(*object.music)) {
            MediaFailure(object, "encoded FD prepare could not start");
            return;
        }
        object.phase = MediaPhase::preparing;
        MediaLog(object, "preparing");
    }

    void ApplyMediaSeek(Object& object) {
        if (object.phase != MediaPhase::ready || !object.pending_seek) return;
        const auto position = std::min<std::uint32_t>(
            *object.pending_seek, static_cast<std::uint32_t>(std::max(0, media_.music->DurationMs(*object.music))));
        media_.music->SeekMs(*object.music, static_cast<std::int32_t>(position));
        object.pending_seek.reset();
        object.last_position = Position(object);
        object.marker_fired = false;
    }

    void StartMedia(Object& object) {
        ApplyMediaSeek(object);
        if (media_.music->Start(*object.music) != audio::EncodedMusicMixer::StartStatus::started)
            MediaFailure(object, "encoded FD playback voice unavailable");
        else
            MediaLog(object, "playing");
    }

    void UpdateVolume(const Object& object) {
        if (object.music) {
            const auto gain = object.volume.Gain(object.channels);
            media_.music->SetVolume(*object.music, static_cast<float>(gain.left), static_cast<float>(gain.right));
        } else {
            mixer_.SetOpenSlesVolume(*object.player, object.volume);
        }
    }

    static void Prefetch(Object& object, std::vector<OpenSlesGuestCallback>& pending, bool sufficient,
                         bool failed = false) {
        if (!object.interfaces.contains("SL_IID_PREFETCHSTATUS")) return;
        object.prefetched = sufficient;
        if (!object.prefetch_callback) return;
        const auto notify = [&](std::uint32_t event) {
            pending.push_back(MakeCallback(object, object.prefetch_callback,
                                           {object.base.Add(kPrefetchOffset).Value(), object.prefetch_context, event}));
        };
        if (failed) {
            if (object.prefetch_mask == 3U) notify(3U);
        } else {
            if (object.prefetch_mask & 1U) notify(1U);
            if (object.prefetch_mask & 2U) notify(2U);
        }
    }

    std::uint32_t Position(const Object& object) const {
        return object.music ? static_cast<std::uint32_t>(media_.music->PositionMs(*object.music))
                            : mixer_.PositionMillis(*object.player);
    }

    void PumpMedia(Object& object, std::vector<OpenSlesGuestCallback>& pending) {
        if (object.phase == MediaPhase::preparing) {
            const auto status = media_.music->PollPrepare(*object.music);
            if (status == audio::EncodedMusicMixer::PrepareStatus::failed) {
                const auto failure = media_.music->PrepareFailure(*object.music);
                MediaFailure(object, failure ? failure->message : "encoded FD prepare failed");
                Prefetch(object, pending, false, true);
            } else if (status == audio::EncodedMusicMixer::PrepareStatus::ready) {
                object.phase = MediaPhase::ready;
                object.channels = media_.music->Channels(*object.music);
                UpdateVolume(object);
                Prefetch(object, pending, true);
                MediaLog(object, "prepared");
                ApplyMediaSeek(object);
                if (object.play_state == kPlayPlaying) StartMedia(object);
            }
        }
        if (object.phase != MediaPhase::ready) return;
        audio::AudioDecodeFailure failure;
        if (media_.music->TakeDecodeFailure(*object.music, &failure)) {
            MediaFailure(object, failure.message, failure);
            Prefetch(object, pending, false, true);
            return;
        }
        const auto position = Position(object);
        if ((object.play_mask & 0x2U) != 0U && object.marker && !object.marker_fired &&
            object.last_position < *object.marker && position >= *object.marker) {
            object.marker_fired = true;
            AddPlayCallback(pending, object, 0x2U);
        }
        if ((object.play_mask & 0x4U) != 0U && object.update_period != 0U &&
            position / object.update_period > object.last_position / object.update_period)
            AddPlayCallback(pending, object, 0x4U);
        if (media_.music->Completed(*object.music)) {
            object.play_state = kPlayPaused;
            if ((object.play_mask & 0x1U) != 0U) AddPlayCallback(pending, object, 0x1U);
        }
        object.last_position = position;
    }

    void AdvanceGeneration(Object& object) {
        if (next_generation_ == std::numeric_limits<std::uint32_t>::max()) {
            throw std::length_error("OpenSL object generation exhausted");
        }
        object.generation = ++next_generation_;
    }

    Object& Allocate(const ObjectKind kind, std::set<std::string> interfaces, const std::uint64_t thread_id) {
        if (objects_.size() >= kMaximumObjects) {
            throw std::length_error("OpenSL object arena exhausted");
        }
        std::size_t offset = next_offset_;
        if (!free_offsets_.empty()) {
            offset = free_offsets_.front();
            free_offsets_.pop_front();
        } else {
            if (next_offset_ > kOpenSlesObjectArenaBytes - kObjectStride) {
                throw std::length_error("OpenSL object arena exhausted");
            }
            next_offset_ += kObjectStride;
        }
        const auto base = kOpenSlesObjectArenaBegin.Add(offset);
        interfaces.insert("SL_IID_OBJECT");
        if (kind == ObjectKind::engine) interfaces.insert("SL_IID_ENGINE");
        if (kind == ObjectKind::output_mix) interfaces.insert("SL_IID_OUTPUTMIX");
        if (kind == ObjectKind::audio_player) interfaces.insert("SL_IID_PLAY");
        Object object;
        AdvanceGeneration(object);
        object.kind = kind;
        object.base = base;
        object.state = kObjectUnrealized;
        object.interfaces = std::move(interfaces);
        Write32(base.Value(), kOpenSlesObjectVtable.Value(), thread_id);
        if (object.interfaces.contains("SL_IID_ENGINE")) {
            Write32(base.Add(4U).Value(), kOpenSlesEngineVtable.Value(), thread_id);
        }
        if (object.interfaces.contains("SL_IID_PLAY")) {
            Write32(base.Add(4U).Value(), kOpenSlesPlayVtable.Value(), thread_id);
        }
        if (object.interfaces.contains("SL_IID_OUTPUTMIX")) {
            Write32(base.Add(4U).Value(), kOpenSlesOutputMixVtable.Value(), thread_id);
        }
        if (object.interfaces.contains("SL_IID_BUFFERQUEUE") ||
            object.interfaces.contains("SL_IID_ANDROIDSIMPLEBUFFERQUEUE")) {
            Write32(base.Add(8U).Value(), kOpenSlesBufferQueueVtable.Value(), thread_id);
        }
        for (const auto& entry : kPlayerInterfaces)
            if (object.interfaces.contains(entry.iid))
                Write32(base.Add(entry.offset).Value(), entry.vtable.Value(), thread_id);
        auto [found, inserted] = objects_.emplace(base.Value(), std::move(object));
        if (!inserted) throw std::logic_error("duplicate OpenSL object address");
        return found->second;
    }

    Object& Require(const std::uint32_t handle) {
        const auto found = objects_.find(ObjectKey(handle));
        if (found == objects_.end() || handle < found->second.base.Value() ||
            handle >= found->second.base.Add(kObjectStride).Value()) {
            throw std::runtime_error("stale or invalid OpenSL interface handle");
        }
        return found->second;
    }

    Object& RequireKind(const std::uint32_t handle, const ObjectKind kind) {
        auto& object = Require(handle);
        if (object.kind != kind) throw std::runtime_error("OpenSL object kind mismatch");
        return object;
    }

    Object& RequirePlayer(const std::uint32_t handle) {
        auto& object = RequireKind(handle, ObjectKind::audio_player);
        if (!object.player.has_value() && !object.music) throw std::runtime_error("OpenSL player has no mixer state");
        return object;
    }

    static std::uint32_t ObjectKey(const std::uint32_t handle) {
        if (handle < kOpenSlesObjectArenaBegin.Value()) return 0U;
        const auto offset = handle - kOpenSlesObjectArenaBegin.Value();
        return kOpenSlesObjectArenaBegin.Value() + static_cast<std::uint32_t>((offset / kObjectStride) * kObjectStride);
    }

    memory::GuestAddress InterfaceHandle(const Object& object, const std::string_view iid) const {
        if (iid == "SL_IID_OBJECT") return object.base;
        if (iid == "SL_IID_ENGINE" || iid == "SL_IID_OUTPUTMIX" || iid == "SL_IID_PLAY") return object.base.Add(4U);
        if (iid == "SL_IID_BUFFERQUEUE" || iid == "SL_IID_ANDROIDSIMPLEBUFFERQUEUE") return object.base.Add(8U);
        for (const auto& entry : kPlayerInterfaces)
            if (iid == entry.iid) return object.base.Add(entry.offset);
        throw std::logic_error("OpenSL interface has no guest handle slot");
    }

    std::optional<std::string> IidName(const memory::GuestAddress address) const {
        const auto found = std::find_if(OpenSlesIids().begin(), OpenSlesIids().end(),
                                        [&](const auto& iid) { return iid.value_address == address; });
        if (found == OpenSlesIids().end()) return std::nullopt;
        return std::string(found->name);
    }

    memory::GuestAddress IidAddress(const std::string_view name) const {
        const auto found = std::find_if(OpenSlesIids().begin(), OpenSlesIids().end(),
                                        [&](const auto& iid) { return iid.name == name; });
        if (found == OpenSlesIids().end()) throw std::logic_error("unknown OpenSL IID name");
        return found->value_address;
    }

    std::optional<std::set<std::string>> PlayerRequests(const A32CallFrame& call, bool pcm,
                                                        std::uint32_t channels) const {
        std::set<std::string> available, incompatible;
        for (const auto& entry : kPlayerInterfaces)
            available.insert(entry.iid);
        if (pcm) {
            available.insert("SL_IID_BUFFERQUEUE");
            available.insert("SL_IID_ANDROIDSIMPLEBUFFERQUEUE");
            incompatible.insert("SL_IID_SEEK");
            if (channels == 1) incompatible.insert("SL_IID_MUTESOLO");
        }
        return RequestedInterfaces(call.Argument(4), call.Argument(5), call.Argument(6),
                                   {"SL_IID_OBJECT", "SL_IID_PLAY"}, call.ThreadId(), available, incompatible);
    }

    std::optional<std::set<std::string>>
    RequestedInterfaces(const std::uint32_t count, const std::uint32_t ids, const std::uint32_t required,
                        const std::set<std::string>& supported, const std::uint64_t thread_id,
                        const std::set<std::string>& explicit_interfaces = {},
                        const std::set<std::string>& incompatible_required = {}) const {
        if (count > 64U || (count != 0U && (ids == 0U || required == 0U))) {
            return std::nullopt;
        }
        auto result = supported;
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto iid_pointer = Read32(ids + index * 4U, thread_id);
            const auto required_value = Read32(required + index * 4U, thread_id);
            const auto name = IidName(memory::GuestAddress{iid_pointer});
            const auto available = name.has_value() &&
                                   (supported.contains(*name) || explicit_interfaces.contains(*name)) &&
                                   !(required_value != 0U && incompatible_required.contains(*name));
            if (!available) {
                if (calls_.logger)
                    calls_.logger->Write(base::LogLevel::warn, "runtime.opensles", "requested interface unavailable",
                                         {}, {{"iid", name.value_or("unknown")}, {"required", required_value != 0U}});
                if (required_value != 0U) return std::nullopt;
                continue;
            }
            result.insert(*name);
        }
        return result;
    }

    static std::vector<std::string_view> ObjectInterfaces(const std::uint32_t object_id) {
        switch (object_id) {
        case kObjectIdEngine: return {"SL_IID_OBJECT", "SL_IID_ENGINE"};
        case kObjectIdOutputMix: return {"SL_IID_OBJECT", "SL_IID_OUTPUTMIX"};
        case kObjectIdAudioPlayer: {
            std::vector<std::string_view> names{"SL_IID_OBJECT", "SL_IID_PLAY", "SL_IID_BUFFERQUEUE",
                                                "SL_IID_ANDROIDSIMPLEBUFFERQUEUE"};
            for (const auto& entry : kPlayerInterfaces)
                names.emplace_back(entry.iid);
            return names;
        }
        default: return {};
        }
    }

    std::uint32_t Read32(const std::uint32_t address, const std::uint64_t thread_id) const {
        std::array<std::byte, 4> bytes{};
        calls_.address_space.Read(memory::GuestAddress{address}, bytes, thread_id);
        std::uint32_t result{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            result |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[index])) << (index * 8U);
        }
        return result;
    }

    bool StringEquals(GuestCString key, std::string_view expected, std::uint64_t thread_id) const {
        for (std::size_t index = 0; index <= expected.size(); ++index) {
            std::array<std::byte, 1> byte{};
            calls_.address_space.Read(key.Address().Add(index), byte, thread_id);
            const auto want = index == expected.size() ? '\0' : expected[index];
            if (std::to_integer<unsigned char>(byte[0]) != static_cast<unsigned char>(want)) return false;
        }
        return true;
    }

    void Write32(const std::uint32_t address, const std::uint32_t value, const std::uint64_t thread_id) const {
        std::array<std::byte, 4> bytes{};
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            bytes[index] = static_cast<std::byte>(value >> (index * 8U));
        }
        calls_.address_space.Write(memory::GuestAddress{address}, bytes, thread_id);
    }

    template <typename Read>
    std::uint32_t WritePlayer32(const A32CallFrame& call, Read read) {
        if (call.Argument(1) == 0U) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        const auto& object = RequirePlayer(call.Argument(0));
        Write32(call.Argument(1), read(object), call.ThreadId());
        return kSuccess;
    }

    static OpenSlesGuestCallback MakeCallback(const Object& object, const std::uint32_t function,
                                              const std::initializer_list<std::uint32_t> arguments) {
        OpenSlesGuestCallback callback;
        callback.function = function;
        callback.argument_count = static_cast<std::uint8_t>(arguments.size());
        std::copy(arguments.begin(), arguments.end(), callback.arguments.begin());
        callback.object_key = object.base.Value();
        callback.generation = object.generation;
        return callback;
    }

    static void AddPlayCallback(std::vector<OpenSlesGuestCallback>& pending, const Object& object,
                                const std::uint32_t event) {
        if (object.play_callback == 0U) return;
        pending.push_back(
            MakeCallback(object, object.play_callback, {object.base.Add(4U).Value(), object.play_context, event}));
    }

    static void AddQueueCallbacks(std::vector<OpenSlesGuestCallback>& pending, const Object& object,
                                  const std::size_t count) {
        if (object.queue_callback == 0U) return;
        for (std::size_t index = 0; index < count; ++index)
            pending.push_back(
                MakeCallback(object, object.queue_callback, {object.base.Add(8U).Value(), object.queue_context}));
    }

    void TopUpQueue(const Object& object, std::vector<OpenSlesGuestCallback>& pending) {
        const auto consumed = mixer_.TopUpBufferQueue(*object.player);
        AddQueueCallbacks(pending, object, consumed.size());
    }

    void DispatchCallbacks(std::vector<OpenSlesGuestCallback>& pending) {
        if (pending.size() > kMaximumOpenSlesPendingCallbacks) pending.resize(kMaximumOpenSlesPendingCallbacks);
        for (const auto& callback : pending)
            callbacks_.Enqueue(callback);
    }

    void Write16(memory::GuestAddress address, std::int16_t value, std::uint64_t thread) const {
        calls_.address_space.Write(address, std::as_bytes(std::span{&value, 1}), thread);
    }

    template <typename Read>
    std::uint32_t WritePlayer16(const A32CallFrame& call, Read read) {
        if (!call.Argument(1)) return kParameterInvalid;
        std::scoped_lock lock(mutex_);
        Write16(memory::GuestAddress{call.Argument(1)}, read(RequirePlayer(call.Argument(0))), call.ThreadId());
        return kSuccess;
    }

    BoundaryCallServices& calls_;
    audio::OpenSlesPcmMixer& mixer_;
    OpenSlesCallbackSink callbacks_;
    OpenSlesMediaHooks media_;
    OpenSlesPcmDevice pcm_device_;
    mutable std::mutex mutex_;
    std::map<std::uint32_t, Object> objects_;
    std::deque<std::size_t> free_offsets_;
    std::size_t next_offset_{};
    std::uint32_t next_generation_{};
};

OpenSlesModule::OpenSlesModule(BoundaryCallServices& calls, audio::OpenSlesPcmMixer& mixer,
                               const OpenSlesCallbackSink callbacks, OpenSlesMediaHooks media,
                               OpenSlesPcmDevice pcm_device)
    : calls_(calls), impl_(std::make_unique<Impl>(calls, mixer, callbacks, std::move(media), pcm_device)) {}

OpenSlesModule::~OpenSlesModule() = default;

BoundaryCallServices& OpenSlesModule::CallServices() noexcept {
    return calls_;
}

void OpenSlesModule::MapGuestObjectArena() {
    impl_->MapGuestObjectArena();
}

std::vector<audio::OpenSlesConsumedBuffer> OpenSlesModule::MixAdditiveStereoPcm16(const std::span<std::int16_t> output,
                                                                                  const std::uint32_t output_rate) {
    return impl_->Mix(output, output_rate);
}

std::vector<audio::OpenSlesConsumedBuffer> OpenSlesModule::MixIntoAccumulator(const std::span<std::int64_t> accumulator,
                                                                              const std::uint32_t output_rate) {
    return impl_->MixInto(accumulator, output_rate);
}

bool OpenSlesModule::CallbackCurrent(const std::uint32_t object_key, const std::uint32_t generation) const {
    return impl_->CallbackCurrent(object_key, generation);
}

#define OGPLAY_DEFINE_OPENSLES(name, id, count, kind, method)                                                          \
    std::uint32_t OpenSlesModule::method(const A32CallFrame& call) {                                                   \
        const auto result = impl_->method(call);                                                                       \
        if (result != 0U) impl_->LogFailure(call, name, result);                                                       \
        return result;                                                                                                 \
    }
OGPLAY_OPENSLES_BOUNDARY_EXPORTS(OGPLAY_DEFINE_OPENSLES)
#undef OGPLAY_DEFINE_OPENSLES

}  // namespace ogplay::runtime
