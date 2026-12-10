#include "ogplay/runtime/boundary/sensor_directory.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace ogplay::runtime {
std::array<float, 3> TransformAndroidMotionVector(std::array<float, 3> v, int host_rotation, int guest_rotation) {
    switch ((host_rotation - guest_rotation + 4) % 4) {
    case 1: return {-v[1], v[0], v[2]};
    case 2: return {-v[0], -v[1], v[2]};
    case 3: return {v[1], -v[0], v[2]};
    default: return v;
    }
}

std::array<float, 4> TransformAndroidRotationVector(std::array<float, 4> q, int host_rotation, int guest_rotation) {
    // SensorManager.getRotationMatrixFromVector is device->world. For v_g=Z(delta)*v_h,
    // R_g=R_h*Z(-delta). Equivalently left-multiply the WORLD->DEVICE quaternion
    // by Z(delta), then conjugate it back to the Android rotation-vector convention.
    const auto half = static_cast<float>((host_rotation - guest_rotation + 4) % 4) * std::numbers::pi_v<float> / 4;
    const auto s = std::sin(half), c = std::cos(half);
    std::array<float, 4> out{c * q[0] - s * q[1], c * q[1] + s * q[0], c * q[2] - s * q[3], c * q[3] + s * q[2]};
    const auto norm = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);
    if (!(norm > 0)) return {0, 0, 0, 1};
    // API19 clients with three/five values reconstruct a non-negative scalar part.
    const auto scale = (out[3] < 0 ? -1.0F : 1.0F) / norm;
    for (auto& value : out)
        value *= scale;
    return out;
}

std::array<float, 3> AndroidOrientationFromRotationVector(std::array<float, 4> q) {
    // OrientationSensor.cpp reads quatToMatrix's R[a][b], whose expressions equal row a, column b
    // of SensorManager.getRotationMatrixFromVector: azimuth uses r10, not r01.
    const auto [x, y, z, w] = q;
    const auto r00 = 1 - 2 * (y * y + z * z), r10 = 2 * (x * y + z * w);
    const auto r20 = 2 * (x * z - y * w), r21 = 2 * (y * z + x * w), r22 = 1 - 2 * (x * x + y * y);
    constexpr auto degrees = 180.0F / std::numbers::pi_v<float>;
    auto azimuth = std::atan2(-r10, r00) * degrees;
    if (azimuth < 0) azimuth += 360;
    return {azimuth, std::atan2(-r21, r22) * degrees, std::asin(std::clamp(r20, -1.0F, 1.0F)) * degrees};
}
}  // namespace ogplay::runtime
