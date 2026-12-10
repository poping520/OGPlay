#pragma once

#include <array>
#include <memory>

namespace ogplay::base {
class Logger;
}

namespace ogplay::hal {
struct MotionSnapshot final {
    struct Sample {
        bool available{}, ready{};
        std::array<float, 5> values{};
    };

    std::array<Sample, 12> samples{};
    int rotation{};  // Android Surface.ROTATION_*, relative to host natural orientation
};

class MotionSensors {
public:
    virtual ~MotionSensors() = default;
    // Guest threads: atomics / value snapshots only; never enter SDL.
    virtual void SetNeeded(bool needed) = 0;
    [[nodiscard]] virtual MotionSnapshot Snapshot() const = 0;
    // The SDL owning thread alone opens/closes sensors and queries display orientation.
    virtual void Pump(bool foreground) = 0;
};

// Null when the host has no motion sensors (desktop hosts); callers then keep the static runtime input provider.
[[nodiscard]] std::shared_ptr<MotionSensors> CreateMotionSensors(base::Logger& logger);
}  // namespace ogplay::hal
