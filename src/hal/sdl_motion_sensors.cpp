#include "ogplay/hal/motion_sensors.h"
#include "ogplay/base/logger.h"

#include <SDL3/SDL.h>
#include "host_platform.h"
#include "ios/game_window.h"
#include "sdl_motion_sensors.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <string>

namespace ogplay::hal {
namespace {
int CurrentMotionRotation(int previous) {
    if constexpr (kIosHost) return ios::MotionRotation(previous);
    const auto display = SDL_GetPrimaryDisplay();
    // SDL_android.c maps Surface rotations to P/L/P_FLIPPED/L_FLIPPED, adding 90
    // for a landscape-natural host. Subtract that natural-orientation offset here.
    const auto current = SDL_GetCurrentDisplayOrientation(display);
    const auto natural = SDL_GetNaturalDisplayOrientation(display);
    int physical{};
    switch (current) {
    case SDL_ORIENTATION_LANDSCAPE: physical = 1; break;
    case SDL_ORIENTATION_PORTRAIT_FLIPPED: physical = 2; break;
    case SDL_ORIENTATION_LANDSCAPE_FLIPPED: physical = 3; break;
    default: break;
    }
    return (physical - (natural == SDL_ORIENTATION_LANDSCAPE ? 1 : 0) + 4) % 4;
}

class SdlMotionSensors final : public MotionSensors {
public:
    explicit SdlMotionSensors(base::Logger& logger) : logger_(logger) {
        if (!SDL_InitSubSystem(SDL_INIT_SENSOR)) throw std::runtime_error(SDL_GetError());
        try {
            int count{};
            std::unique_ptr<SDL_SensorID, decltype(&SDL_free)> ids(SDL_GetSensors(&count), SDL_free);
            if (!ids) throw std::runtime_error(SDL_GetError());
            const auto selected = SelectMotionSensors(ids.get(), count);
            for (std::size_t slot = 0; slot < selected.size(); ++slot) {
                sensors_[slot].id = selected[slot];
                snapshot_.samples[slot].available = selected[slot] != 0;
            }
            SDL_GetEventFilter(&previous_filter_, &previous_data_);
            // Keep updates out of the frontend event queue. A filter also distinguishes a real
            // first sample (including all zeros) from SDL_GetSensorData's initial zero buffer.
            SDL_SetEventFilter(Filter, this);
            SDL_SetEventEnabled(SDL_EVENT_SENSOR_UPDATE, true);
        } catch (...) {
            SDL_QuitSubSystem(SDL_INIT_SENSOR);
            throw;
        }
    }

    ~SdlMotionSensors() override {
        Close();
        SDL_SetEventFilter(previous_filter_, previous_data_);
        SDL_QuitSubSystem(SDL_INIT_SENSOR);
    }

    void SetNeeded(bool needed) override { needed_.store(needed); }

    MotionSnapshot Snapshot() const override {
        const std::lock_guard lock(mutex_);
        return snapshot_;
    }

    void Pump(bool foreground) override {
        const auto rotation = CurrentMotionRotation(std::max(last_rotation_, 0));
        {
            const std::lock_guard lock(mutex_);
            snapshot_.rotation = rotation;
        }
        if (rotation != last_rotation_) {
            last_rotation_ = rotation;
            logger_.Write(base::LogLevel::info, "hal.motion_sensors", "host rotation", {},
                          {{"rotation", static_cast<std::int64_t>(rotation)}});
        }
        const bool wanted = foreground && needed_.load();
        if (wanted == active_) return;
        if (!wanted) {
            Close();
            return;
        }
        for (auto& entry : sensors_) {
            if (!entry.id) continue;
            entry.sensor = SDL_OpenSensor(entry.id);
            if (!entry.sensor) {
                const auto error = std::string(SDL_GetError());
                Close();
                throw std::runtime_error("SDL motion sensor open: " + error);
            }
        }
        active_ = true;
        logger_.Write(base::LogLevel::info, "hal.motion_sensors", "host sensors opened");
    }

private:
    static bool SDLCALL Filter(void* data, SDL_Event* event) {
        auto& self = *static_cast<SdlMotionSensors*>(data);
        if (event->type == SDL_EVENT_SENSOR_UPDATE) {
            for (std::size_t type = 0; type < self.sensors_.size(); ++type) {
                if (!self.sensors_[type].id || self.sensors_[type].id != event->sensor.which) continue;
                const std::lock_guard lock(self.mutex_);
                auto& sample = self.snapshot_.samples[type];
                std::copy_n(event->sensor.data, sample.values.size(), sample.values.begin());
                sample.ready = true;
                break;
            }
            return false;
        }
        return !self.previous_filter_ || self.previous_filter_(self.previous_data_, event);
    }

    void Close() {
        bool had_sensor = false;
        for (auto& entry : sensors_) {
            if (!entry.sensor) continue;
            SDL_CloseSensor(entry.sensor);
            entry.sensor = nullptr;
            had_sensor = true;
        }
        {
            const std::lock_guard lock(mutex_);
            for (auto& sample : snapshot_.samples)
                sample.ready = false;
        }
        active_ = false;
        if (had_sensor) logger_.Write(base::LogLevel::info, "hal.motion_sensors", "host sensors closed");
    }

    struct Sensor {
        SDL_SensorID id{};
        SDL_Sensor* sensor{};
    };

    std::array<Sensor, 12> sensors_{};
    mutable std::mutex mutex_;
    MotionSnapshot snapshot_;
    std::atomic<bool> needed_{};
    bool active_{};
    int last_rotation_{-1};
    base::Logger& logger_;
    SDL_EventFilter previous_filter_{};
    void* previous_data_{};
};
}  // namespace

std::shared_ptr<MotionSensors> CreateMotionSensors(base::Logger& logger) {
    return std::make_shared<SdlMotionSensors>(logger);
}
}  // namespace ogplay::hal
