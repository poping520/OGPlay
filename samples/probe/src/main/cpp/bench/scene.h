// Data shared between the game thread (which simulates a frame) and the GL thread (which draws it):
// the static world and the per-frame render packet. Metres, Y up, the cloud deck at y = 0.
#pragma once

#include <GLES2/gl2.h>
#include <stdint.h>

#include <vector>

#include "assets.h"
#include "config.h"
#include "math.h"

namespace bench {

enum Material : uint8_t { kMatPalette, kMatWhite, kMatGlass, kMatDeck, kMatHull, kMatGreen, kMatCount };

int MaterialFromName(const std::string& name);
void LogError(const char* message);

// The three stages of tools/bench_assets/layout.py; only one is on screen at a time.
enum SetMask : uint32_t { kSetCity = 1, kSetDescent = 2, kSetBridge = 4 };

const Vec3 kPlazaCenter = {-40, 340, 1180};
const Vec3 kTerraceCenter = {0, 600, 140};
const Vec3 kElevatorBase = {180, 0, -700};
const Vec3 kBridgeStart = {-640, 660, -420};
constexpr float kBridgeHeading = 0.13159f;  // atan2(18, 136)
constexpr float kBridgeLength = 1360.0f;

// A landmark or prop drawn on its own, with a far level of detail where the pack has one.
struct Instance {
    const Mesh* near_mesh;
    const Mesh* far_mesh;
    uint32_t sets;
    Mat4 model;
    Vec3 center, lo, hi;
    float radius, seed;
};

// Fillers of one map cell and material merged at the far level of detail.
struct Batch {
    int material = 0;
    Vec3 lo, hi;
    std::vector<Vertex> vertices;
    std::vector<uint16_t> indices;
    GLuint vbo = 0, ibo = 0;
};

// A map cell of filler towers: drawn per instance when close, as merged batches when far.
struct Cell {
    uint32_t sets;
    Vec3 lo, hi;
    std::vector<int> instances;  // Into World::fillers.
    std::vector<int> batches;
};

struct Lane {
    uint32_t sets = 0;
    std::vector<Vec3> points;  // Closed polyline.
    std::vector<float> lengths;
    float total = 0;
    Vec3 Eval(float s, Vec3* tangent) const;
};

class World {
public:
    bool Build(const Pack& pack, std::string& error);
    std::vector<Instance> landmarks, fillers;
    std::vector<Cell> cells;
    std::vector<Batch> batches;
    std::vector<Lane> lanes;
};

enum ItemKind : uint8_t { kItemMesh, kItemBatch, kItemSkinned, kItemMech, kItemBanners };

struct DrawItem {
    uint8_t kind, material;
    uint16_t submesh;
    const Mesh* mesh;
    int batch;  // Static batch index.
    int bones;  // Offset of the 3x4 palette in Packet::bones, or -1.
    float depth;
    Mat4 model;
    float tint[4];    // rgb instance tint, a emission gain
    float params[2];  // seed, fog scale
};

// Billboards relit from the cloud atlas: lit and shade are square-root encoded, HDR up to 6.
struct SpriteVertex {
    float x, y, z, u, v;
    uint8_t lit[4];    // rgb, a coverage
    uint8_t shade[4];  // rgb, a fog amount
};

static_assert(sizeof(SpriteVertex) == 28, "sprite vertex");

struct GlowVertex {
    float x, y, z, u, v;
    uint8_t r, g, b, a;  // a scales the colour up to HDR 6.
};

static_assert(sizeof(GlowVertex) == 24, "glow vertex");

struct CameraState {
    Vec3 eye, target;
    float fov, roll, near_z, far_z;
    Mat4 view, proj, viewproj;
};

// Sun, sky and haze of a shot; director.lua blends them around each cut.
struct Look {
    Vec3 sun, sun_color, warm, cool, zenith, cloud_lit, cloud_shade;
    float sun_power, ambient, density, height_fog, height_scale, glow;
};

enum PostIndex {
    kExposure,
    kBloom,
    kBloomThreshold,
    kShafts,
    kMotionBlur,
    kSaturation,
    kContrast,
    kVignette,
    kGrain,
    kFade,
    kFlash,
    kTitle,
    kPostCount
};

enum Stage { kStageLua, kStagePhysics, kStageAi, kStageAnim, kStageParticles, kStageCull, kStageCount };

struct PointLight {
    Vec3 pos;
    float radius;
    Vec3 color;
};

struct Packet {
    int frame = 0, loop_frame = 0, shot = 0, subtitle = 0;
    uint32_t set = kSetCity;
    float time = 0;
    CameraState cam;
    Mat4 prev_viewproj;
    Look look;
    Mat4 static_shadow, dynamic_shadow;
    bool static_shadow_dirty = true;
    float dynamic_shadow_radius = 100;
    PointLight lights[2];
    float ship_shade[4];  // Centre x, z and half extents of the dusk under the mothership.
    float ship_shade_strength = 0;
    float shield[4];  // Dome centre and radius.
    float shield_level = 0;
    Vec3 shield_hit;
    std::vector<DrawItem> opaque, static_casters, dynamic_casters;
    std::vector<float> bones;
    std::vector<Vertex> mech_vertices, banner_vertices;
    int mech_count = 0;
    std::vector<SpriteVertex> sprites;  // Sorted back to front.
    std::vector<GlowVertex> glows;
    float post[kPostCount];
    float targets[4 * 12] = {};  // Screen x, y (0..1), distance, id for the HUD.
    // Minimap for the Java HUD: camera x, z, yaw, entity count, then x, z, kind per entity.
    std::vector<float> map;
    int target_count = 0;
    float stage_ms[kStageCount];
    int lua_kb = 0, particles = 0, bodies = 0, patches = 0;
};

}  // namespace bench
