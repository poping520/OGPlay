// Game-thread simulation: Lua game scripts, traffic, crowd, hero, dropship, debris physics,
// particles, animation, culling and render-packet assembly.
#pragma once

#include <android/asset_manager.h>

#include <string>
#include <vector>

#include "assets.h"
#include "jobs.h"
#include "scene.h"

struct lua_State;

namespace bench {

class Audio;

struct Vehicle {
    int lane, sublane, model, leader;
    float s, speed, accel, lateral, bob;
    Vec3 pos, forward, tint;
    float bank;
};

struct Agent {
    Vec3 pos, vel, target;
    float speed_target, heading, phase, run, idle;
    int state;
    Vec3 tint;
};

struct Debris {
    Vec3 pos, vel, spin, size;
    Quat rot;
    float life;
    int sleeping;
};

struct Particle {
    Vec3 pos, vel;
    float age, life, size, grow, drag, gravity;
    uint8_t r, g, b, a;
    uint8_t kind;  // 0 soft glow, 1 spark streak, 2 smoke
};

struct Event {
    int kind;  // 0 lightning, 1 explosion, 2 sparks burst
    Vec3 pos;
    float strength;
};

class Simulation {
public:
    bool Init(AAssetManager* assets, const Pack* pack, const World* world, Audio* audio, std::string& error);
    void Shutdown();
    void Step(int frame, const float* drones, int drone_count, float aspect, Packet& out);

    // State the Lua bindings read and write.
    const World* world = nullptr;
    const Pack* pack = nullptr;
    std::vector<Vehicle> vehicles;
    std::vector<Agent> agents;
    float light_level[kLights];
    CameraState camera = {};
    Lighting lighting = {};
    float post[kPostCount];
    int shot = 0, subtitle = 0;
    float time_scale = 1.0f;
    Vec3 dropship_pos = {}, dropship_aim = {}, dropship_forward = {0, 0, 1};
    float hero_gesture = 0;
    Vec3 hero_pos = {}, hero_facing = {0, 0, 1};
    int hero_car = 0;
    std::vector<Event> events;

private:
    void Reset();
    void RunScripts(int loop_frame);
    void Simulate(float dt);
    void Animate(float dt);
    void UpdateParticles(float dt);
    void Build(Packet& out, const float* drones, int drone_count, float aspect);
    void Explode(Vec3 pos, float strength);
    void Emit(const Particle& p, bool additive);
    void AssignLights(const Light* lights, Vec3 center, float radius, uint8_t* out) const;
    void SampleClip(const Clip* clip, float t, Quat* rot, Vec3* pos) const;
    void PoseToPalette(const Quat* rot, const Vec3* pos, Vec3 root, float heading, float* palette, Mat4* model) const;

    lua_State* lua_ = nullptr;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> scripts_;
    Audio* audio_ = nullptr;
    Jobs jobs_;
    Rng rng_{1};
    int loop_frame_ = 0, frame_ = 0;
    float sim_time_ = 0;
    std::vector<Debris> debris_;
    std::vector<Particle> additive_, alpha_;
    std::vector<float> palettes_;  // Crowd palettes, 21 bones x 12 floats each.
    std::vector<Mat4> agent_models_;
    std::vector<Vertex> hero_vertices_;
    float hero_palette_[21 * 12];
    Mat4 prev_viewproj_ = Identity();
    float flash_ = 0, sky_flash_ = 0, shake_ = 0;
    Vec3 lightning_pos_ = {};
    int lightning_frames_ = 0;
    uint32_t video_seed_ = 0;
    std::vector<uint32_t> ticker_;
    // Video feed tables, as a software decoder's colour conversion: sine, per-pixel radius and palette.
    int8_t video_sine_[256];
    std::vector<uint8_t> video_radius_;
    uint32_t video_palette_[256];
    const Mesh* car_meshes_[3] = {};
    const Mesh* crowd_ = nullptr;
    const Mesh* hero_ = nullptr;
    const Mesh* dropship_ = nullptr;
    const Mesh* drone_ = nullptr;
    const Mesh* spire_ = nullptr;
    const Clip* walk_ = nullptr;
    const Clip* run_ = nullptr;
    const Clip* idle_ = nullptr;
    const Clip* gesture_ = nullptr;
    std::vector<int> cell_head_, cell_next_;
    std::vector<int> scratch_;
    std::vector<float> car_distance_;
    std::vector<int> sort_order_;
    std::vector<float> sort_depth_;
    Vec3 explosion_pos_ = {}, last_dropship_ = {};
    int next_debris_ = 0, prev_shot_ = -1;
};

}  // namespace bench
