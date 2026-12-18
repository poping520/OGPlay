#include "../sdl_motion_sensors.h"

namespace ogplay::hal {

MotionSensorIds SelectMotionSensors(const SDL_SensorID* ids, int count) {
    MotionSensorIds selected{};
    // SDL CoreMotion already reports acceleration in m/s² and rotation in rad/s.
    for (int i = 0; i < count; ++i) {
        const auto id = ids[i];
        const auto type = SDL_GetSensorTypeForID(id);
        if (type != SDL_SENSOR_ACCEL && type != SDL_SENSOR_GYRO) continue;
        const std::size_t slot = type == SDL_SENSOR_ACCEL ? 1U : 4U;
        selected[slot] = id;
    }
    return selected;
}
}  // namespace ogplay::hal
