// Game-thread simulation: Lua game scripts, pedestrians, traffic, pilots, rigid bodies, animation,
// particles, culling and render-packet assembly. Every subsystem runs in every shot, so the frame
// cost stays comparable while the camera only looks at some of them.
#pragma once

#include <android/asset_manager.h>

#include <string>
#include <vector>

#include "assets.h"
#include "codegen.h"
#include "crowd.h"
#include "jobs.h"
#include "physics.h"
#include "scene.h"

struct lua_State;

namespace bench {

class Audio;

struct Vehicle {
    int lane, sublane, model, leader;
    float s, speed, accel, lateral, bank;
    Vec3 pos, forward, tint;
};

struct Citizen {
    Vec3 pos;
    float speed, heading, face, phase, run, idle;
    int gesture;  // 0 idle, 1 look up, 2 point
    float gesture_weight;
    Vec3 tint;
};

struct Fighter {
    Vec3 pos, vel, up, goal, axis;
    float speed, phase, lead, health, bank;
    int target;  // Another fighter, or -1 for the goal.
};

struct Missile {
    Vec3 pos, vel;
    int target;
    float life;
};

struct Swarm {  // Goals of the physical drones.
    Vec3 goal, axis;
    float speed, phase;
};

constexpr float kCitizenDrawDistance = 500;

struct Mech {
    Vec3 pos;
    float yaw, pitch, clip_time, thrust;
    int clip;  // 0 kneel, 1 launch, 2 fly
    bool skinned;
};

struct Beam {
    Vec3 from, to;
    float width, level;
};

struct Event {
    int kind;  // 0 explosion, 1 sparks, 2 collapse, 3 sound only
    Vec3 pos;
    float strength;
};

// How a sprite particle is drawn; its motion lives in SpriteParticle.
struct SpriteStyle {
    uint8_t cell;
    Vec3 lit, shade;
    float alpha;
};

struct Spark {
    Vec3 pos, vel, color;
    float age, life, width, gravity;
};

class Simulation {
public:
    bool Init(AAssetManager* assets, const Pack* pack, const World* world, Audio* audio, std::string& error);
    void Step(int frame, const float* drones, int drone_count, float aspect, Packet& out);

    // Milliseconds one subsystem needs for a fixed amount of work, or a negative value for a bad index.
    // Only valid between frames; the caller restarts the loop afterwards.
    enum Suite {
        kSuiteScript,
        kSuitePhysics,
        kSuiteCrowd,
        kSuiteAnimation,
        kSuiteParticles,
        kSuiteCodegen,
        kSuiteCount
    };

    double RunSuite(int suite);

    // State the Lua bindings read and write.
    const World* world = nullptr;
    const Pack* pack = nullptr;
    Physics physics;
    Crowd plaza, terrace;
    Codegen codegen;
    std::vector<Vehicle> vehicles;
    std::vector<Citizen> citizens;
    std::vector<Fighter> fighters;
    std::vector<Missile> missiles;
    std::vector<Swarm> swarm;
    Mech mechs[kMechs];
    Beam beam = {};
    CameraState camera = {};
    Look look = {};
    float post[kPostCount];
    int shot = 0, subtitle = 0;
    uint32_t set = kSetCity;
    Vec3 ship_pos = {};
    float ship_yaw = 0, ship_pitch = 0, ship_scale = 0;
    Vec3 shadow_center = {}, focus = {};
    float shadow_radius = 1000, focus_radius = 100;
    float cloud_level = 0;
    float shield[4] = {}, shield_level = 0;
    Vec3 shield_hit = {};
    std::vector<Event> events;

    void Fire(int fighter);
    bool Launch(int fighter, int target);
    void Spawn(int fighter, Vec3 pos, Vec3 vel);

private:
    void Reset();
    void RunScripts(int loop_frame);
    void MoveVehicles(float dt);
    void Fly(float dt);
    void MoveCitizens(float dt);
    void RunEvents();
    void Animate(float dt);
    void SkinMech(int index, Vertex* target);
    void UpdateParticles(float dt);
    void EmitTrails();
    void Smoke(Vec3 pos, Vec3 vel, float size, float life, bool fire, float alpha);
    void AddSpark(Vec3 pos, Vec3 vel, Vec3 color, float life, float width, float gravity);
    void Explode(Vec3 pos, float strength);

    void Build(Packet& out, const float* drones, int drone_count, float aspect);
    void BuildCamera(Packet& out, float aspect);
    void BuildStatics(Packet& out);
    void BuildActors(Packet& out, const float* drones, int drone_count);
    void BuildSprites(Packet& out);
    void BuildGlows(Packet& out);
    void BuildHud(Packet& out, const float* drones, int drone_count);
    void AddMesh(Packet& out, const Mesh* mesh, const Mat4& model, float depth, Vec3 tint, float seed, float fog,
                 bool shadow);
    void AddSprite(Vec3 pos, float size, int cell, float angle, Vec3 lit, Vec3 shade, float alpha, float fog);
    float FogAmount(Vec3 pos) const;
    void SampleClip(const Clip* clip, float t, Quat* rot, Vec3* pos) const;
    void PoseToPalette(const Skeleton& skeleton, const Quat* rot, const Vec3* pos, float* palette) const;

    lua_State* lua_ = nullptr;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> scripts_;
    Audio* audio_ = nullptr;
    Jobs jobs_;
    Rng rng_{1};
    int loop_frame_ = 0, frame_ = 0, prev_shot_ = -1;
    float sim_time_ = 0;
    std::vector<SpriteParticle> particles_;
    std::vector<SpriteStyle> styles_;
    std::vector<Spark> sparks_;
    std::vector<float> palettes_;  // One 3x4 matrix per bone and citizen.
    std::vector<Mat4> citizen_models_;
    std::vector<float> steer_;  // Input blocks of the steering kernels.
    std::vector<int> order_;

    struct Billboard {
        Vec3 pos;
        float depth, size, angle, alpha, fog;
        Vec3 lit, shade;
        int cell;
    };

    std::vector<Billboard> billboards_;
    std::vector<uint32_t> sprite_order_;

    struct FixedCloud {
        uint32_t set;
        Vec3 pos;
        float size, alpha;
        int cell;
    };

    std::vector<FixedCloud> fixed_clouds_;

    Mat4 prev_viewproj_ = Identity();
    Frustum frustum_ = {};
    float shake_ = 0, blast_ = 0;
    Vec3 blast_pos_ = {};

    const Mesh* car_meshes_[3][2] = {};
    const Mesh* citizen_meshes_[3][2] = {};
    const Mesh *interceptor_[2] = {}, *raider_[2] = {}, *liner_[2] = {}, *ship_[2] = {};
    const Mesh *drone_ = nullptr, *missile_ = nullptr, *crate_ = nullptr, *mech_ = nullptr;
    const Mesh* sections_[kBridgeSections] = {};
    const Mesh* debris_[12] = {};
    const Clip *walk_ = nullptr, *run_ = nullptr, *idle_ = nullptr, *look_up_ = nullptr, *point_ = nullptr;
    const Clip* mech_clips_[3] = {};
    const Skeleton *human_ = nullptr, *mech_bones_ = nullptr;
};

}  // namespace bench
