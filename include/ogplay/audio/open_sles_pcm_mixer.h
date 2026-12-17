#pragma once

#include <condition_variable>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <mutex>
#include <span>
#include <vector>
#include <utility>

#include "ogplay/audio/pcm_mix.h"

namespace ogplay::audio {

enum class OpenSlesPlayState : std::uint8_t { stopped, paused, playing };

enum class OpenSlesPlayerKind : std::uint8_t {
    buffer_queue,
    audio_track_stream,
    audio_track_static,
};

struct OpenSlesPcmFormat final {
    std::uint32_t sample_rate{};
    std::uint8_t channels{};
    std::uint8_t bits_per_sample{};
};

struct OpenSlesQueueState final {
    std::uint32_t count{};
    std::uint32_t play_index{};
};

struct OpenSlesConsumedBuffer final {
    std::uint64_t player{};
    std::uint64_t sequence{};
};

struct OpenSlesPlayerSnapshot final {
    std::size_t queued_bytes{};
    std::uint64_t consumed_source_frames{};
    std::uint64_t underrun_output_frames{};
    std::uint64_t underrun_count{};
    OpenSlesPlayerKind kind{OpenSlesPlayerKind::buffer_queue};
};

enum class OpenSlesEnqueueResult : std::uint8_t {
    enqueued,
    interrupted,
    player_destroyed,
};

struct OpenSlesEnqueueProgress final {
    std::size_t bytes{};
    std::optional<std::uint64_t> stop_generation;
};

class OpenSlesPcmMixer final {
public:
    using PlayerId = std::uint64_t;
    static constexpr std::size_t kMaximumBufferBytes = 16U * 1024U * 1024U;

    [[nodiscard]] PlayerId CreatePlayer(OpenSlesPcmFormat format,
                                        std::uint8_t queue_capacity);
    void DestroyPlayer(PlayerId player) noexcept;
    [[nodiscard]] bool HasPlayer(PlayerId player) const;
    void SetPlayerKind(PlayerId player, OpenSlesPlayerKind kind);
    [[nodiscard]] OpenSlesPlayerKind PlayerKind(PlayerId player) const;
    // Required before playing a buffer_queue; no implicit device configuration.
    void SetPrefetchFrames(PlayerId player, std::size_t frames);
    // Pulls only a PLAYING buffer_queue; completion does not advance playback position.
    [[nodiscard]] std::vector<OpenSlesConsumedBuffer> TopUpBufferQueue(PlayerId player);
    [[nodiscard]] std::optional<std::vector<std::pair<PlayerId, OpenSlesPlayerSnapshot>>>
    TrySnapshotBufferQueues() const;
    void SetPlaybackRate(PlayerId player, float rate);
    void SetLoop(PlayerId player, std::uint32_t start_frame,
                 std::uint32_t end_frame, std::int32_t loop_count);
    [[nodiscard]] bool Enqueue(PlayerId player, std::span<const std::byte> pcm);
    // Enqueues the frames that fit once at least one frame and queue item fit.
    // Reuse progress for all portions of one AudioTrack MODE_STREAM write.
    [[nodiscard]] OpenSlesEnqueueResult EnqueueBlocking(PlayerId player, std::span<const std::byte> pcm,
                                                        std::size_t maximum_queued_bytes,
                                                        OpenSlesEnqueueProgress* progress = nullptr);
    [[nodiscard]] std::size_t QueuedBytes(PlayerId player) const;
    [[nodiscard]] OpenSlesPlayerSnapshot Snapshot(PlayerId player) const;
    [[nodiscard]] std::optional<OpenSlesPlayerSnapshot> TrySnapshot(PlayerId player) const;
    [[nodiscard]] std::size_t BlockingWriterCount() const noexcept;
    // Interrupt this player's current blocking enqueues. Later calls can wait again.
    void InterruptWriters(PlayerId player);
    // Process teardown is sticky: wake current writers and reject later ones.
    [[nodiscard]] std::size_t InterruptBlockingWaits() noexcept;
    void Clear(PlayerId player);
    void ClearQueueKeepHead(PlayerId player);
    [[nodiscard]] OpenSlesQueueState QueueState(PlayerId player) const;
    void SetPlayState(PlayerId player, OpenSlesPlayState state);
    [[nodiscard]] OpenSlesPlayState PlayState(PlayerId player) const;
    [[nodiscard]] std::uint32_t PositionMillis(PlayerId player) const;
    [[nodiscard]] std::uint32_t PositionFrames(PlayerId player) const;
    void SetOpenSlesVolume(PlayerId player, const OpenSlesVolume& volume);
    void SetVolume(PlayerId player, std::int16_t millibel);
    void SetStereoVolume(PlayerId player, float left, float right);
    void SetAudioStream(PlayerId player, std::int32_t stream);
    void SetStreamGain(std::int32_t stream, float gain);
    void SetMute(PlayerId player, bool mute);
    void EnableStereoPosition(PlayerId player, bool enabled);
    void SetStereoPosition(PlayerId player, std::int16_t permille);

    [[nodiscard]] std::vector<OpenSlesConsumedBuffer> MixIntoAccumulator(std::span<std::int64_t> accumulator,
                                                                         std::uint32_t output_rate,
                                                                         std::vector<PlayerId>* starved = nullptr);
    [[nodiscard]] std::vector<OpenSlesConsumedBuffer> MixAdditiveStereoPcm16(
        std::span<std::int16_t> output, std::uint32_t output_rate);

private:
    struct Buffer final {
        std::uint64_t sequence{};
        std::vector<std::byte> pcm;
    };
    struct Player final {
        OpenSlesPcmFormat format;
        OpenSlesPlayerKind kind{OpenSlesPlayerKind::buffer_queue};
        std::uint8_t capacity{};
        std::size_t prefetch_frames{};
        std::size_t released{};
        std::size_t pulled_frames{};
        bool had_data{};
        OpenSlesPlayState state{OpenSlesPlayState::stopped};
        OpenSlesVolume volume;
        float left_volume{1.0F};
        float right_volume{1.0F};
        float playback_rate{1.0F};
        std::int32_t audio_stream{3};
        std::uint32_t play_index{};
        std::uint64_t next_sequence{1U};
        double frame_position{};
        double played_source_frames{};
        std::uint64_t underrun_output_frames{};
        std::uint64_t underrun_count{};
        bool underrun_active{};
        std::int16_t carry_left{};
        std::int16_t carry_right{};
        bool has_carry{};
        std::uint32_t loop_start{};
        std::uint32_t loop_end{};
        std::int32_t loop_count{};
        std::int32_t loops_remaining{};
        std::uint64_t stop_generation{};
        std::uint64_t writer_interrupt_generation{};
        std::vector<Buffer> queue;
    };

    [[nodiscard]] static std::size_t BytesPerFrame(OpenSlesPcmFormat format);
    [[nodiscard]] static std::int16_t Sample(const Player& player,
                                             const Buffer& buffer,
                                             std::size_t frame,
                                             std::size_t channel);
    [[nodiscard]] Player& Require(PlayerId player);
    [[nodiscard]] const Player& Require(PlayerId player) const;
    [[nodiscard]] static std::size_t QueuedBytes(const Player& player);
    [[nodiscard]] static double PrefetchedFrames(const Player& player);
    static void TopUp(Player& player, PlayerId id, std::vector<OpenSlesConsumedBuffer>& consumed);
    void ReplaceStatic(Player& player, std::span<const std::byte> pcm);
    [[nodiscard]] bool MixPlayerFrame(Player& player, PlayerId id,
                                      std::size_t out_frame,
                                      double left_gain, double right_gain,
                                      std::span<std::int64_t> accumulator,
                                      std::vector<OpenSlesConsumedBuffer>& consumed,
                                      double step);

    mutable std::mutex mutex_;
    std::condition_variable queue_changed_;
    std::map<PlayerId, Player> players_;
    std::array<float, 10> stream_gains_{1,1,1,1,1,1,1,1,1,1};
    PlayerId next_player_{1U};
    std::size_t blocking_writers_{};
    bool interrupted_{};
};

}  // namespace ogplay::audio
