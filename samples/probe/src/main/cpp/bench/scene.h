// Data shared between the game thread (which simulates a frame) and the GL thread (which draws it):
// the static city and the per-frame render packet.
#pragma once

#include <GLES2/gl2.h>
#include <stdint.h>

#include <vector>

#include "assets.h"
#include "config.h"
#include "math.h"

namespace bench {

enum Material : uint8_t { kMatPalette = 0, kMatFacade0 = 1, kMatCount = 5 };

int MaterialFromName(const std::string& name);

struct Light {
    Vec3 pos;
    float radius;
    Vec3 color;
    float intensity;
};

// Towers, slabs, skyways and street props merged per chunk and material, like engine static batching.
struct StaticBatch {
    int material = 0;
    Vec3 lo, hi;
    std::vector<Vertex> vertices;
    std::vector<uint16_t> indices;
    GLuint vbo = 0, ibo = 0;
};

struct Tower {
    const Mesh* mesh;
    Mat4 model;
    Vec3 lo, hi;  // World bounds, also used for collisions.
};

struct Lane {
    std::vector<Vec3> points;  // Closed polyline.
    std::vector<float> lengths;
    float total = 0;
    Vec3 Eval(float s, Vec3* tangent) const;
};

struct GroundRange {
    uint32_t first, count;
    Vec3 lo, hi;
    bool pavement;
};

struct Placement {
    Vec3 pos;
    float yaw;
    int kind;
};

class World {
public:
    void Build(const class Pack& pack);
    std::vector<Tower> towers;
    std::vector<StaticBatch> batches;
    std::vector<Lane> lanes;
    std::vector<Light> lights;            // Base colours; intensity comes from the sign scripts.
    std::vector<Placement> holograms;     // Hologram quads (kind: 0 plaza frame, 1 building wall).
    std::vector<Placement> vents;         // Steam emitters.
    std::vector<Placement> lamps;         // Light cones.
    std::vector<Placement> sparks;        // Welding spark emitters high on towers.
    std::vector<Vertex> ground_vertices;  // Street level (asphalt) and raised slabs (pavement).
    std::vector<uint16_t> ground_indices;
    std::vector<GroundRange> ground_ranges;  // Street tiles and per-chunk pavement slabs.
    Vec3 spire_pos, plaza_center;
    // Uniform grid over tower bounds for debris collisions.
    static constexpr int kGrid = 32;
    static constexpr float kCell = 1600.0f / kGrid;
    std::vector<int> grid[kGrid * kGrid];
    void Overlapping(Vec3 lo, Vec3 hi, std::vector<int>& out) const;

private:
    void AddToBatch(int chunk, int material, const Mesh& mesh, const Submesh& sub, const Mat4& model, uint8_t seed);
    std::vector<int> batch_index_;  // chunk * kMatCount + material -> current batch
};

enum ItemKind : uint8_t { kItemMesh, kItemBatch, kItemSkinned, kItemHero, kItemDebris, kItemDrones, kItemGround };

struct DrawItem {
    uint8_t kind;
    uint8_t material;
    uint16_t submesh;
    uint8_t lights[kLightsPerDraw];
    const Mesh* mesh;
    int batch;  // Static batch or ground range index.
    int bones;  // Offset of the 3x4 palette in Packet::bones, or -1.
    float depth;
    Mat4 model;
    float tint[4];    // rgb instance tint, a unused
    float params[4];  // x emissive gain, y gloss
};

struct HoloItem {
    Mat4 model;
    float frame[4];  // atlas offset and scale
    float tint[4];   // rgb, a intensity
    bool video;
    float depth;
};

struct ConeItem {
    Mat4 model;
    float tint[4];
    float depth;
};

struct PVertex {
    float x, y, z, u, v;
    uint8_t r, g, b, a;
};

static_assert(sizeof(PVertex) == 24, "particle vertex");

struct CameraState {
    Vec3 eye, target;
    float fov, roll, near_z, far_z;
    Mat4 view, proj, viewproj;
};

struct Lighting {
    Vec3 fog, sky, ground, moon_dir, moon_color, lamp_tint, ad_tint;
};

enum PostIndex {
    kExposure,
    kBloom,
    kFocus,
    kFocusRange,
    kMotionBlur,
    kLetterbox,
    kFade,
    kFlash,
    kGrain,
    kVignette,
    kAberration,
    kSaturation,
    kDof,
    kTitle,
    kRain,
    kSkyFlash,
    kFogDensity,
    kFogHeight,
    kBloomThreshold,
    kPostCount
};

enum Stage { kStageLua, kStageSim, kStageAnim, kStageParticles, kStageCull, kStageCount };

struct Packet {
    int frame = 0, loop_frame = 0, shot = 0, subtitle = 0;
    float time = 0;
    CameraState cam, reflect_cam;
    Mat4 prev_viewproj;
    Vec3 spot_pos, spot_dir, spot_color;
    float spot_cos_outer, spot_cos_inner, spot_falloff;
    Mat4 shadow_viewproj;
    Light lights[kLights];
    std::vector<DrawItem> opaque, reflect, shadow;
    std::vector<HoloItem> holos;
    std::vector<ConeItem> cones;
    std::vector<float> bones;
    std::vector<Vertex> hero_vertices, debris_vertices, drone_vertices;
    std::vector<PVertex> particles_add, particles_alpha, streaks;
    std::vector<uint32_t> video;
    Lighting lighting = {};
    float post[kPostCount];
    float targets[4 * 12];  // Screen x, y (0..1), distance, id for the HUD.
    // Minimap for the Java HUD: camera x, z, yaw, entity count, then x, z, kind per entity.
    std::vector<float> map;
    int target_count = 0;
    float stage_ms[kStageCount];
    int lua_kb = 0, vehicles_near = 0, particles = 0;
};

}  // namespace bench
