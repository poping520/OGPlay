// Workload sizes of the Probe 3D benchmark. Any change here makes FPS incomparable with earlier
// runs, so bump kWorkloadVersion with it; the version is logged with every OGBench result.
#pragma once

namespace bench {

constexpr int kWorkloadVersion = 1;

constexpr int kLoopFrames = 1800;  // 30 s of content at a fixed 1/60 s step; the world resets each loop.
constexpr float kStep = 1.0f / 60.0f;
constexpr int kShots = 8;

constexpr int kVehicles = 320;
constexpr int kNearVehicleDistance = 320;  // Beyond this, vehicles are drawn as batched light streaks.
constexpr int kCrowd = 160;
constexpr int kMaxDrones = 64;
constexpr int kDebris = 320;
constexpr int kMaxParticles = 6144;
constexpr int kRainStreaks = 12000;
constexpr int kLights = 64;
constexpr int kLightsPerDraw = 4;
constexpr int kHolograms = 28;
// Rasterize the hologram feed at higher resolution without changing its 256x128 design grid.
constexpr int kVideoScale = 6;
constexpr int kVideoW = 256 * kVideoScale;
constexpr int kVideoH = 128 * kVideoScale;
constexpr int kTickerH = 16 * kVideoScale;
constexpr int kShadowSize = 512;
constexpr int kWorkers = 2;
constexpr int kMapEntities = 512;  // Minimap entries handed to the Java HUD each frame.

}  // namespace bench
