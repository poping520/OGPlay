#include "ogplay/hal/motion_sensors.h"

namespace ogplay::hal {

// Desktop hosts have no motion sensors: the guest keeps the static pose.
std::shared_ptr<MotionSensors> CreateMotionSensors(base::Logger&) {
    return nullptr;
}

}  // namespace ogplay::hal
