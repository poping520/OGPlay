#pragma once

#include <SDL3/SDL_sensor.h>
#include <array>

namespace ogplay::hal {
// Indexed by MotionSnapshot sample slot. Zero means the host has no matching sensor.
using MotionSensorIds = std::array<SDL_SensorID, 12>;
MotionSensorIds SelectMotionSensors(const SDL_SensorID* ids, int count);
}  // namespace ogplay::hal
