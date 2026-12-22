// Workload sizes of the Probe 3D benchmark. Any change here makes FPS incomparable with earlier
// runs, so bump kWorkloadVersion with it; the version is logged with every OGBench result.
#pragma once

namespace bench {

constexpr int kWorkloadVersion = 2;

constexpr int kLoopFrames = 2400;  // 40 s of content at a fixed 1/60 s step; the world resets each loop.
constexpr float kStep = 1.0f / 60.0f;
constexpr int kShots = 8;

// The scene renders at a fixed size and is scaled to the surface, so devices are comparable.
constexpr int kRenderW = 1280;
constexpr int kRenderH = 720;
constexpr int kStaticShadow = 2048;  // Rendered once per shot.
constexpr int kDynamicShadow = 1024;

constexpr int kCars = 200;
constexpr int kPlazaCrowd = 96;
constexpr int kTerraceCrowd = 40;
constexpr int kCitizens = kPlazaCrowd + kTerraceCrowd;
constexpr int kFighters = 20;  // Even: interceptors, odd: raiders.
constexpr int kDrones = 72;
constexpr int kMissiles = 40;
constexpr int kJavaDrones = 32;
constexpr int kMechs = 3;
constexpr int kBridgeSections = 17;
constexpr int kFragments = 150;
constexpr int kCrates = 40;
constexpr int kBanners = 4;
constexpr int kBannerW = 6;
constexpr int kBannerH = 14;
constexpr int kMaxSprites = 3000;
constexpr int kMaxSparks = 1600;
constexpr int kWorkers = 2;
constexpr int kMapEntities = 512;  // Minimap entries handed to the Java HUD each frame.

}  // namespace bench
