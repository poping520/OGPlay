#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/base/layered_frame.h"
#include "ogplay/base/version.h"

namespace ogplay::agent {

class McpSessionControl;

struct FrameSnapshot final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t sequence{};
    std::vector<std::uint8_t> rgba8;
    std::shared_ptr<const std::vector<std::uint8_t>> shared_rgba8{};
    std::shared_ptr<const base::LayeredFrame> layers{};  // instead of pixels; blended when a capture reads them

    [[nodiscard]] std::span<const std::uint8_t> Pixels() const {
        if (layers) return layers->Flatten();
        return shared_rgba8 ? std::span<const std::uint8_t>(*shared_rgba8) : std::span<const std::uint8_t>(rgba8);
    }
};

// JPEG (quality 85) bytes of a validated RGBA8 frame.
[[nodiscard]] std::vector<std::uint8_t> EncodeFrameJpeg(const FrameSnapshot& frame);

struct FrameSnapshotMetadata final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t sequence{};
};

class FrameSnapshotStore final {
public:
    [[nodiscard]] std::optional<FrameSnapshot> Publish(FrameSnapshot frame);
    [[nodiscard]] std::optional<FrameSnapshot> Latest() const;
    [[nodiscard]] std::optional<FrameSnapshotMetadata> LatestMetadata() const;
    [[nodiscard]] std::optional<FrameSnapshot> Take();
    void PublishMetadata(FrameSnapshotMetadata metadata);
    [[nodiscard]] std::uint64_t PixelSequence() const;
    // Installed before workers start; invoked without the store lock.
    void SetCaptureRequest(std::function<void(bool)> request);
    [[nodiscard]] std::optional<FrameSnapshot>
    Capture(std::chrono::milliseconds timeout = std::chrono::milliseconds(500));

private:
    mutable std::mutex mutex_;
    std::optional<FrameSnapshot> latest_;
    void PublishMetadataLocked(FrameSnapshotMetadata metadata);
    std::atomic<std::uint64_t> metadata_version_{}, metadata_size_{}, metadata_sequence_{};
    std::condition_variable ready_;
    std::function<void(bool)> capture_request_;
};

struct McpPointerEvent final {
    enum class Type : std::uint8_t { button, motion };

    std::uint64_t request_sequence{};
    std::uint64_t frame_sequence{};
    std::uint32_t x{};
    std::uint32_t y{};
    Type type{};
    bool pressed{};
};

class McpInputQueue final {
public:
    static constexpr std::size_t kMaximumPendingGestures = 64U;
    static constexpr std::uint32_t kMaximumSwipeSteps = 120U;

    [[nodiscard]] std::optional<std::uint64_t> TryEnqueueClick(std::uint64_t frame_sequence, std::uint32_t x,
                                                               std::uint32_t y);
    [[nodiscard]] std::optional<std::uint64_t> TryEnqueueSwipe(std::uint64_t frame_sequence, std::uint32_t start_x,
                                                               std::uint32_t start_y, std::uint32_t end_x,
                                                               std::uint32_t end_y, std::uint32_t steps);
    [[nodiscard]] std::optional<McpPointerEvent> TakeNextPointerEvent();
    [[nodiscard]] std::size_t PendingGestures() const;
    void CancelPending();

private:
    struct GestureState final {
        std::uint64_t request_sequence{};
        std::uint64_t frame_sequence{};
        std::uint32_t start_x{};
        std::uint32_t start_y{};
        std::uint32_t end_x{};
        std::uint32_t end_y{};
        std::uint32_t move_steps{};
        std::uint32_t next_phase{};
    };

    mutable std::mutex mutex_;
    std::deque<GestureState> gestures_;
    std::uint64_t next_request_sequence_{1U};
};

class McpProtocolAdapter final {
public:
    explicit McpProtocolAdapter(FrameSnapshotStore& frames, std::string server_version = std::string(base::Version()));
    McpProtocolAdapter(FrameSnapshotStore& frames, McpInputQueue& inputs,
                       std::string server_version = std::string(base::Version()));
    McpProtocolAdapter(FrameSnapshotStore& frames, McpInputQueue& inputs, McpSessionControl& session_control,
                       std::string server_version = std::string(base::Version()));

    // Notifications return nullopt. Requests always return one JSON-RPC response.
    [[nodiscard]] std::optional<std::string> Handle(std::string_view request) const;

private:
    FrameSnapshotStore& frames_;
    McpInputQueue* inputs_{};
    McpSessionControl* session_control_{};
    std::string server_version_;
};

}  // namespace ogplay::agent
