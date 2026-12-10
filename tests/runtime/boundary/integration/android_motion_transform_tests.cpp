#include "ogplay/runtime/boundary/sensor_directory.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include <doctest/doctest.h>

namespace {
using namespace ogplay::runtime;
using Vec = std::array<float, 3>;
using Quat = std::array<float, 4>;

void Near(Vec actual, Vec expected, float tolerance = 0.0001F) {
    for (std::size_t i = 0; i < actual.size(); ++i)
        CHECK(actual[i] == doctest::Approx(expected[i]).epsilon(tolerance).scale(1));
}

Vec Gravity(Quat q) {
    // SensorManager.java getRotationMatrixFromVector R[6..8] = world +Z in device axes.
    const auto [x, y, z, w] = q;
    return {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
}

std::vector<AndroidSensorSample> Read(AndroidSensorStream& stream) {
    std::array<AndroidSensorSample, 32> events;
    const auto count = stream.Read(events);
    return {events.begin(), events.begin() + static_cast<std::ptrdiff_t>(count)};
}
}  // namespace

TEST_CASE("Android motion vectors preserve screen direction for all host and guest rotations") {
    const Vec h{2, 3, 4};
    const std::array<Vec, 4> screens{h, Vec{-3, 2, 4}, Vec{-2, -3, 4}, Vec{3, -2, 4}};
    for (int rh = 0; rh < 4; ++rh) {
        for (int rg = 0; rg < 4; ++rg) {
            INFO("Rh=" << rh << " Rg=" << rg);
            const auto guest = TransformAndroidMotionVector(h, rh, rg);
            Near(guest, screens[static_cast<std::size_t>((rh - rg + 4) % 4)]);
            // Independently project the guest vector to its screen axes.
            const std::array<Vec, 4> guest_screens{guest, Vec{-guest[1], guest[0], guest[2]},
                                                   Vec{-guest[0], -guest[1], guest[2]},
                                                   Vec{guest[1], -guest[0], guest[2]}};
            Near(guest_screens[static_cast<std::size_t>(rg)], screens[static_cast<std::size_t>(rh)]);
            if (rh == rg) CHECK(guest == h);
        }
    }
}

TEST_CASE("Android motion rotation vectors agree with transformed gravity at every rotation") {
    const float half = std::sqrt(0.5F);
    for (const Quat q :
         {Quat{0, 0, 0, 1}, Quat{half, 0, 0, half}, Quat{0, half, 0, half}, Quat{0.5F, 0.5F, 0.5F, 0.5F}}) {
        for (int rh = 0; rh < 4; ++rh) {
            for (int rg = 0; rg < 4; ++rg) {
                INFO("Rh=" << rh << " Rg=" << rg);
                const auto guest = TransformAndroidRotationVector(q, rh, rg);
                Near(Gravity(guest), TransformAndroidMotionVector(Gravity(q), rh, rg));
                CHECK(guest[3] >= 0);
                // API19's three/five-element input reconstructs w with the positive square root.
                auto reconstructed = guest;
                reconstructed[3] =
                    std::sqrt(std::max(0.0F, 1 - guest[0] * guest[0] - guest[1] * guest[1] - guest[2] * guest[2]));
                Near(Gravity(reconstructed), Gravity(guest), 0.001F);
            }
        }
    }
}

TEST_CASE("Android motion orientation follows API19 OrientationSensor Euler conventions") {
    Near(AndroidOrientationFromRotationVector({0, 0, 0, 1}), {0, 0, 0});
    const float half = std::sqrt(0.5F);
    Near(AndroidOrientationFromRotationVector({half, 0, 0, half}), {0, -90, 0});
    Near(AndroidOrientationFromRotationVector({0, half, 0, half}), {0, 0, -90}, 0.001F);
    // Flat, turned 90 degrees counter-clockwise: the top edge points west (legacy azimuth 270).
    Near(AndroidOrientationFromRotationVector({0, 0, half, half}), {270, 0, 0});
    // Flat, turned clockwise: the top edge points east.
    Near(AndroidOrientationFromRotationVector({0, 0, -half, half}), {90, 0, 0});
}

TEST_CASE("Android motion live provider shares static Clock scheduling and warmup samples") {
    auto directory = StaticAndroidSensorDirectory();
    std::int64_t now{};
    AndroidMotionSnapshot snapshot;
    for (auto& sample : snapshot.samples)
        sample.available = true;
    int rg = 1;
    std::vector<int> missing;
    auto live = MakeLiveAndroidSensorSource(
        directory, [&] { return now; },
        {[&] { return snapshot; }, [&] { return rg; }, {}, [&](int type) { missing.push_back(type); }});
    auto fixed = MakeStaticAndroidSensorSource(directory, [&] { return now; });
    auto a = live->OpenStream(), b = fixed->OpenStream();
    for (const auto& sensor : directory->Sensors()) {
        REQUIRE(a->Enable(sensor.handle, 20000));
        REQUIRE(b->Enable(sensor.handle, 20000));
    }
    CHECK_FALSE(a->HasEvents());
    now = 20000 * 1000;
    const auto cold = Read(*a), baseline = Read(*b);
    REQUIRE(cold.size() == baseline.size());
    for (std::size_t i = 0; i < cold.size(); ++i) {
        CHECK(cold[i].timestamp == baseline[i].timestamp);
        CHECK(cold[i].values == baseline[i].values);
    }
    CHECK(missing.empty());
    snapshot.rotation = 3;
    snapshot.samples[1] = {true, true, {2, 3, 4, 0, 0}};
    snapshot.samples[11] = {true, true, {0, 0, 0, 1, -1}};
    now += 20000 * 1000;
    const auto actual = Read(*a), timed = Read(*b);
    REQUIRE(actual.size() == timed.size());
    for (std::size_t i = 0; i < actual.size(); ++i) {
        CHECK(actual[i].timestamp == timed[i].timestamp);
        if (actual[i].type == 1) {
            Near({actual[i].values[0], actual[i].values[1], actual[i].values[2]}, {-2, -3, 4});
            CHECK(actual[i].values[3] == timed[i].values[3]);  // HIGH accuracy bit layout
        }
        if (actual[i].type == 3) Near({actual[i].values[0], actual[i].values[1], actual[i].values[2]}, {180, 0, 0});
    }
    // Flush preserves timestamp/meta ordering, and does not sample a separate timeline.
    REQUIRE(a->Flush());
    REQUIRE(b->Flush());
    const auto flushed_a = Read(*a), flushed_b = Read(*b);
    REQUIRE(flushed_a.size() == flushed_b.size());
    for (std::size_t i = 0; i < flushed_a.size(); ++i) {
        CHECK(flushed_a[i].type == flushed_b[i].type);
        CHECK(flushed_a[i].values == flushed_b[i].values);
    }
}

TEST_CASE("Android motion missing host types keep static pose and report once per type") {
    const auto directory = StaticAndroidSensorDirectory();
    std::int64_t now{};
    std::vector<int> missing;
    AndroidMotionSnapshot host;
    for (const int type : {1, 2, 4})
        host.samples[static_cast<std::size_t>(type)].available = true;
    auto live = MakeLiveAndroidSensorSource(
        directory, [&] { return now; },
        {[&] { return host; }, [] { return 3; }, {}, [&](int type) { missing.push_back(type); }});
    auto fixed = MakeStaticAndroidSensorSource(directory, [&] { return now; });
    auto a = live->OpenStream(), b = fixed->OpenStream();
    for (const int type : {3, 9, 10, 11}) {
        REQUIRE(a->Enable(type, 10000));
        REQUIRE(b->Enable(type, 10000));
    }
    for (int i = 0; i < 3; ++i) {
        now += 10000 * 1000;
        const auto actual = Read(*a), expected = Read(*b);
        REQUIRE(actual.size() == expected.size());
        for (std::size_t j = 0; j < actual.size(); ++j)
            CHECK(actual[j].values == expected[j].values);
    }
    std::sort(missing.begin(), missing.end());
    CHECK(missing == std::vector<int>{3, 9, 10, 11});
}

TEST_CASE("Android motion demand counts all Java and NDK streams and releases subscriptions on close") {
    std::vector<bool> needed;
    auto source = MakeLiveAndroidSensorSource(
        StaticAndroidSensorDirectory(), [] { return std::int64_t{}; },
        {[] { return AndroidMotionSnapshot{}; }, [] { return 0; }, [&](bool value) { needed.push_back(value); }, {}});
    auto java_queue = source->OpenStream(), ndk_queue = source->OpenStream();
    CHECK_FALSE(java_queue->Enable(999, 0));
    REQUIRE(java_queue->Enable(1, 5000));
    REQUIRE(java_queue->Enable(1, 10000));
    REQUIRE(ndk_queue->Enable(1, 5000));
    REQUIRE(ndk_queue->Enable(11, 5000));
    CHECK(needed == std::vector<bool>{true});
    REQUIRE(java_queue->Disable(1));
    CHECK_FALSE(java_queue->Disable(1));
    CHECK(needed == std::vector<bool>{true});
    ndk_queue.reset();
    CHECK(needed == std::vector<bool>{true, false});
    REQUIRE(java_queue->Enable(2, 10000));
    CHECK(needed == std::vector<bool>{true, false, true});
    java_queue.reset();
    CHECK(needed == std::vector<bool>{true, false, true, false});
}
