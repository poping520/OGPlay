#include "../sdl_motion_sensors.h"
#include <android/sensor.h>
#include <stdexcept>

namespace ogplay::hal {

MotionSensorIds SelectMotionSensors(const SDL_SensorID* ids, int count) {
    MotionSensorIds selected{};
    auto* manager = ASensorManager_getInstance();
    ASensorList native_sensors{};
    const int native_count = ASensorManager_getSensorList(manager, &native_sensors);
    if (count != native_count) throw std::runtime_error("SDL Android sensor directory differs from NDK directory");
    // SDL_androidsensor.c enumerates this ASensorList in precisely the same order.
    for (const int type : {1, 2, 4, 9, 10, 11}) {
        auto sensor = ASensorManager_getDefaultSensorEx(manager, type, false);
        if (!sensor) sensor = ASensorManager_getDefaultSensorEx(manager, type, true);
        if (!sensor) continue;
        for (int i = 0; i < count; ++i) {
            if (native_sensors[i] != sensor) continue;
            const auto id = ids[i];
            if (SDL_GetSensorNonPortableTypeForID(id) != type)
                throw std::runtime_error("SDL Android sensor type differs from NDK type");
            selected[static_cast<std::size_t>(type)] = id;
        }
    }
    return selected;
}
}  // namespace ogplay::hal
