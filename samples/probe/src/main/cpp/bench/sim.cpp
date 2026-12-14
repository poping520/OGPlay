#include "sim.h"

#include <time.h>

#include <algorithm>

#include "audio.h"

namespace bench {

lua_State* CreateLua(Simulation* sim);
bool RunChunk(lua_State* L, const std::vector<uint8_t>& code, const std::string& name, std::string& error);
bool CallGlobal(lua_State* L, const char* function, int argument, std::string& error);
int LuaKilobytes(lua_State* L);
void CloseLua(lua_State* L);

namespace {

constexpr int kBones = 21;
constexpr float kPlaza = 110.0f;
constexpr float kAgentCell = 4.0f;
constexpr int kAgentGrid = 60;

double NowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int8_t Q(float v) {
    return (int8_t)lrintf(Clamp(v, -1.0f, 1.0f) * 127.0f);
}

const Vec3 kCarColors[] = {{0.55f, 0.04f, 0.06f}, {0.05f, 0.16f, 0.5f}, {0.85f, 0.85f, 0.88f}, {0.8f, 0.55f, 0.05f},
                           {0.05f, 0.45f, 0.5f},  {0.5f, 0.05f, 0.45f}, {0.12f, 0.12f, 0.14f}, {0.3f, 0.6f, 0.15f}};
const Vec3 kJackets[] = {{0.55f, 0.08f, 0.1f}, {0.1f, 0.3f, 0.55f},  {0.7f, 0.6f, 0.2f},    {0.15f, 0.15f, 0.17f},
                         {0.1f, 0.45f, 0.4f},  {0.45f, 0.2f, 0.55f}, {0.75f, 0.75f, 0.72f}, {0.6f, 0.3f, 0.1f}};
const char* const kScripts[] = {"signs.lua", "traffic.lua", "crowd.lua", "director.lua", "main.lua"};

}  // namespace

bool Simulation::Init(AAssetManager* assets, const Pack* pack_in, const World* world_in, Audio* audio,
                      std::string& error) {
    pack = pack_in;
    world = world_in;
    audio_ = audio;
    car_meshes_[0] = pack->FindMesh("car_sedan");
    car_meshes_[1] = pack->FindMesh("car_van");
    car_meshes_[2] = pack->FindMesh("car_sport");
    crowd_ = pack->FindMesh("crowd");
    hero_ = pack->FindMesh("hero");
    dropship_ = pack->FindMesh("dropship");
    drone_ = pack->FindMesh("drone");
    spire_ = pack->FindMesh("spire");
    walk_ = pack->FindClip("walk");
    run_ = pack->FindClip("run");
    idle_ = pack->FindClip("idle");
    gesture_ = pack->FindClip("gesture");
    if (!car_meshes_[0] || !car_meshes_[1] || !car_meshes_[2] || !crowd_ || !hero_ || !dropship_ || !drone_ ||
        !spire_ || !walk_ || !run_ || !idle_ || !gesture_ || pack->Bones().size() != kBones) {
        error = "scene pack lacks a required mesh, clip or skeleton";
        return false;
    }
    for (const char* name : kScripts) {
        std::vector<uint8_t> code;
        std::string path = std::string("bench/scripts/") + name;
        if (!ReadAsset(assets, path.c_str(), code)) {
            error = "missing asset " + path;
            return false;
        }
        scripts_.emplace_back(name, std::move(code));
    }
    lua_ = CreateLua(this);
    for (auto& script : scripts_)
        if (!RunChunk(lua_, script.second, script.first, error)) return false;
    vehicles.resize(kVehicles);
    agents.resize(kCrowd);
    debris_.resize(kDebris);
    palettes_.resize((size_t)kCrowd * kBones * 12);
    agent_models_.resize(kCrowd);
    hero_vertices_.resize(hero_->vertex_count);
    ticker_.resize(kVideoW * kTickerH);
    for (int i = 0; i < 256; ++i) {
        float phase = (float)i / 256.0f * 6.2831853f;
        video_sine_[i] = (int8_t)lrintf(sinf(phase) * 127.0f);
        Vec3 c = V3(0.5f + 0.5f * sinf(phase * 3.0f), 0.25f + 0.25f * sinf(phase * 2.0f + 1.0f),
                    0.6f + 0.4f * cosf(phase * 2.0f));
        video_palette_[i] = (uint32_t)lrintf(Saturate(c.x) * 255.0f) | ((uint32_t)lrintf(Saturate(c.y) * 255.0f) << 8) |
                            ((uint32_t)lrintf(Saturate(c.z) * 255.0f) << 16) | 0xff000000u;
    }
    video_radius_.resize((size_t)kVideoW * kVideoH);
    for (int y = 0; y < kVideoH; ++y)
        for (int x = 0; x < kVideoW; ++x) {
            // Keep the ring centred on the same texel in the original design grid.
            constexpr float offset = (kVideoScale - 1) * 0.5f;
            float fx = (x - offset) / kVideoW - 0.5f, fy = (y - offset) / kVideoH - 0.45f;
            video_radius_[(size_t)y * kVideoW + x] =
                (uint8_t)((int)(sqrtf(fx * fx * 4.0f + fy * fy) * 40.0f * 256.0f / 6.2831853f) & 255);
        }
    cell_head_.assign(kAgentGrid * kAgentGrid, -1);
    cell_next_.assign(kCrowd, -1);
    jobs_.Start(kWorkers);
    Reset();
    std::string lua_error;
    if (!CallGlobal(lua_, "reset", 0, lua_error)) {
        error = "lua reset: " + lua_error;
        return false;
    }
    return true;
}

void Simulation::Shutdown() {
    jobs_.Stop();
    if (lua_) CloseLua(lua_);
    lua_ = nullptr;
}

void Simulation::Reset() {
    rng_ = Rng(0xC0FFEEu);
    const std::vector<Lane>& lanes = world->lanes;
    float total = 0;
    for (const Lane& lane : lanes)
        total += lane.total;
    // The hero car drives the outer canyon lane; the rest spread over all lanes by length.
    for (int i = 0; i < kVehicles; ++i) {
        Vehicle& v = vehicles[(size_t)i];
        float pick = ((float)i + 0.5f) / kVehicles * total;
        int lane = 0;
        while (lane + 1 < (int)lanes.size() && pick > lanes[(size_t)lane].total)
            pick -= lanes[(size_t)lane++].total;
        v.lane = lane;
        v.s = pick + rng_.Range(-4.0f, 4.0f);
        v.sublane = rng_.Int(2);
        v.model = rng_.Int(10) < 5 ? 0 : (rng_.Int(2) ? 1 : 2);
        v.speed = rng_.Range(18.0f, 28.0f);
        v.accel = 0;
        v.lateral = v.sublane ? 3.6f : -3.6f;
        v.bob = rng_.Range(0, kTau);
        v.bank = 0;
        v.leader = -1;
        v.tint = kCarColors[rng_.Int(8)];
        v.pos = lanes[(size_t)lane].Eval(v.s, &v.forward);
    }
    hero_car = 0;
    Vehicle& hero_car_ref = vehicles[0];
    hero_car_ref.lane = 4;
    hero_car_ref.s = 120.0f;
    hero_car_ref.model = 2;
    hero_car_ref.tint = V3(0.95f, 0.7f, 0.15f);
    hero_car_ref.speed = 38.0f;

    for (int i = 0; i < kCrowd; ++i) {
        Agent& a = agents[(size_t)i];
        float angle = rng_.Range(0, kTau), radius = rng_.Range(20.0f, 100.0f);
        a.pos = V3(cosf(angle) * radius, 0.3f, sinf(angle) * radius);
        a.vel = V3(0, 0, 0);
        a.target = a.pos;
        a.speed_target = 0;
        a.heading = rng_.Range(0, kTau);
        a.phase = rng_.Range(0, 1);
        a.run = rng_.Range(0, 1);
        a.idle = rng_.Range(0, 3);
        a.state = 0;
        a.tint = kJackets[rng_.Int(8)];
    }
    for (Debris& d : debris_)
        d.life = 0;
    additive_.clear();
    alpha_.clear();
    hero_pos = V3(18.0f, 0.3f, 26.0f);
    hero_facing = Normalize(V3(-0.35f, 0, 1.0f));
    for (float& l : light_level)
        l = 1.0f;
    for (float& p : post)
        p = 0.0f;
    lighting = {};
    flash_ = sky_flash_ = shake_ = 0;
    lightning_frames_ = 0;
    time_scale = 1.0f;
    sim_time_ = 0;
    dropship_pos = last_dropship_ = V3(0, 120, 0);
    dropship_aim = V3(0, 0, 0);
    dropship_forward = V3(0, 0, 1);
    next_debris_ = 0;
    prev_shot_ = -1;
    car_distance_.assign(kVehicles, 1e9f);
}

void Simulation::RunScripts(int loop_frame) {
    events.clear();
    std::string error;
    if (!CallGlobal(lua_, "update", loop_frame, error)) {
        static bool reported = false;
        if (!reported) reported = true, post[kTitle] = -1;  // Shown by the HUD as a script failure.
    }
}

void Simulation::Explode(Vec3 pos, float strength) {
    flash_ = 1.0f;
    shake_ = 1.0f;
    explosion_pos_ = pos;
    for (int i = 0; i < 96; ++i) {
        Debris& d = debris_[(size_t)(next_debris_++ % kDebris)];
        d.pos = pos + rng_.Direction() * 2.0f;
        Vec3 dir = rng_.Direction();
        dir.y = fabsf(dir.y) * 1.4f + 0.3f;
        d.vel = Normalize(dir) * rng_.Range(8.0f, 30.0f) * strength;
        d.spin = rng_.Direction() * rng_.Range(2.0f, 12.0f);
        d.size = V3(rng_.Range(0.3f, 1.6f), rng_.Range(0.15f, 0.6f), rng_.Range(0.3f, 1.4f));
        d.rot = QAxis(rng_.Direction(), rng_.Range(0, kTau));
        d.life = rng_.Range(6.0f, 9.0f);
        d.sleeping = 0;
    }
    for (int i = 0; i < 700; ++i) {
        Particle p = {};
        Vec3 dir = rng_.Direction();
        bool fire = i < 260, spark = i >= 260 && i < 560;
        p.pos = pos + dir * rng_.Range(0.0f, 3.0f);
        p.vel = dir * (spark ? rng_.Range(15.0f, 45.0f) : rng_.Range(2.0f, 9.0f)) + V3(0, fire ? 3.0f : 1.0f, 0);
        p.life = spark ? rng_.Range(0.6f, 1.6f) : (fire ? rng_.Range(0.5f, 1.4f) : rng_.Range(3.0f, 6.0f));
        p.size = spark ? 0.12f : (fire ? rng_.Range(1.5f, 3.5f) : rng_.Range(2.0f, 4.0f));
        p.grow = fire ? 2.5f : (spark ? 0.0f : 1.6f);
        p.drag = spark ? 0.4f : 1.4f;
        p.gravity = spark ? -9.8f : (fire ? 2.0f : 1.2f);
        p.kind = spark ? 1 : (fire ? 0 : 2);
        if (fire)
            p.r = 255, p.g = (uint8_t)rng_.Range(90, 180), p.b = 40, p.a = 255;
        else if (spark)
            p.r = 255, p.g = 200, p.b = 120, p.a = 255;
        else
            p.r = p.g = p.b = (uint8_t)rng_.Range(20, 45), p.a = 200;
        Emit(p, p.kind != 2);
    }
    if (audio_) audio_->Trigger(kSoundExplosion, strength, 1.0f, 0.0f);
}

void Simulation::Emit(const Particle& p, bool additive) {
    std::vector<Particle>& pool = additive ? additive_ : alpha_;
    if (additive_.size() + alpha_.size() >= (size_t)kMaxParticles) return;
    pool.push_back(p);
}

void Simulation::Simulate(float dt) {
    // Lanes: sort vehicles by distance along each lane and record the leader for the scripts.
    const std::vector<Lane>& lanes = world->lanes;
    std::vector<int>& order = scratch_;
    for (size_t lane = 0; lane < lanes.size(); ++lane) {
        order.clear();
        for (int i = 0; i < kVehicles; ++i)
            if (vehicles[(size_t)i].lane == (int)lane) order.push_back(i);
        std::sort(order.begin(), order.end(),
                  [&](int a, int b) { return vehicles[(size_t)a].s < vehicles[(size_t)b].s; });
        for (size_t k = 0; k < order.size(); ++k)
            vehicles[(size_t)order[k]].leader = order.size() > 1 ? order[(k + 1) % order.size()] : -1;
    }
    for (int i = 0; i < kVehicles; ++i) {
        Vehicle& v = vehicles[(size_t)i];
        const Lane& lane = lanes[(size_t)v.lane];
        v.speed = Clamp(v.speed + v.accel * dt, 0.0f, i == hero_car ? 48.0f : 36.0f);
        v.s = fmodf(v.s + v.speed * dt, lane.total);
        float target = v.sublane ? 3.6f : -3.6f;
        if (i == hero_car) target = 5.0f * sinf(sim_time_ * 0.9f);
        float old_lateral = v.lateral;
        v.lateral += (target - v.lateral) * Saturate(dt * 1.5f);
        Vec3 tangent;
        Vec3 center = lane.Eval(v.s, &tangent);
        Vec3 ahead;
        lane.Eval(v.s + 12.0f, &ahead);
        Vec3 right = Normalize(Cross(V3(0, 1, 0), tangent));
        v.bob += dt * 1.7f;
        v.pos = center + right * v.lateral + V3(0, 0.35f * sinf(v.bob), 0);
        v.forward = Normalize(Lerp(tangent, ahead, 0.5f));
        float turn = Dot(Cross(tangent, ahead), V3(0, 1, 0));
        float target_bank = Clamp(-turn * 2.5f + (v.lateral - old_lateral) / fmaxf(dt, 1e-4f) * 0.08f, -0.6f, 0.6f);
        v.bank += (target_bank - v.bank) * Saturate(dt * 3.0f);
    }

    Vec3 delta = dropship_pos - last_dropship_;
    if (Length(V3(delta.x, 0, delta.z)) > 0.01f) dropship_forward = Normalize(V3(delta.x, 0, delta.z));
    last_dropship_ = dropship_pos;

    for (const Event& e : events) {
        if (e.kind == 0) {
            sky_flash_ = 1.0f;
            lightning_pos_ = e.pos;
            lightning_frames_ = 10;
            video_seed_ = rng_.Next();
            if (audio_) audio_->Trigger(kSoundThunder, e.strength, rng_.Range(0.8f, 1.1f), rng_.Range(-0.6f, 0.6f));
        } else if (e.kind == 1) {
            Explode(e.pos, e.strength);
        } else {
            for (int i = 0; i < 80; ++i) {
                Particle p = {};
                p.pos = e.pos;
                p.vel = rng_.Direction() * rng_.Range(4.0f, 14.0f);
                p.life = rng_.Range(0.4f, 1.2f);
                p.size = 0.08f;
                p.drag = 0.3f;
                p.gravity = -9.8f;
                p.kind = 1;
                p.r = 255, p.g = 220, p.b = 150, p.a = 255;
                Emit(p, true);
            }
            if (audio_) audio_->Trigger(kSoundSparks, e.strength, 1.0f, 0.0f);
        }
    }
    flash_ *= powf(0.02f, dt);
    sky_flash_ *= powf(0.004f, dt);
    shake_ *= powf(0.1f, dt);
    if (lightning_frames_ > 0) --lightning_frames_;

    // Debris rigid bodies against the ground, the skyway deck ring and tower boxes.
    std::vector<int>& near_towers = scratch_;
    for (Debris& d : debris_) {
        if (d.life <= 0) continue;
        d.life -= dt;
        if (d.sleeping > 30) continue;
        d.vel.y -= 9.8f * dt;
        d.vel *= 1.0f - 0.15f * dt;
        Vec3 prev = d.pos;
        d.pos += d.vel * dt;
        float spin = Length(d.spin);
        if (spin > 1e-4f) d.rot = QNormalize(QMul(QAxis(d.spin * (1.0f / spin), spin * dt), d.rot));
        float floor_y = 0.3f + d.size.y * 0.5f;
        bool on_deck_ring =
            fabsf(d.pos.x) < 398.0f && fabsf(d.pos.z) < 398.0f && (fabsf(d.pos.x) > 382.0f || fabsf(d.pos.z) > 382.0f);
        if (on_deck_ring && prev.y >= 34.0f && d.pos.y < 34.0f + d.size.y * 0.5f) floor_y = 34.0f + d.size.y * 0.5f;
        if (d.pos.y < floor_y) {
            d.pos.y = floor_y;
            if (d.vel.y < 0) d.vel.y = -d.vel.y * 0.35f;
            d.vel.x *= 0.7f, d.vel.z *= 0.7f;
            d.spin *= 0.6f;
            d.sleeping = Length(d.vel) < 0.6f ? d.sleeping + 1 : 0;
        }
        world->Overlapping(d.pos - d.size, d.pos + d.size, near_towers);
        for (int index : near_towers) {
            const Tower& t = world->towers[(size_t)index];
            if (d.pos.x < t.lo.x || d.pos.x > t.hi.x || d.pos.z < t.lo.z || d.pos.z > t.hi.z || d.pos.y > t.hi.y)
                continue;
            float px[4] = {d.pos.x - t.lo.x, t.hi.x - d.pos.x, d.pos.z - t.lo.z, t.hi.z - d.pos.z};
            int axis = (int)(std::min_element(px, px + 4) - px);
            if (axis == 0) d.pos.x = t.lo.x, d.vel.x = -fabsf(d.vel.x) * 0.4f;
            if (axis == 1) d.pos.x = t.hi.x, d.vel.x = fabsf(d.vel.x) * 0.4f;
            if (axis == 2) d.pos.z = t.lo.z, d.vel.z = -fabsf(d.vel.z) * 0.4f;
            if (axis == 3) d.pos.z = t.hi.z, d.vel.z = fabsf(d.vel.z) * 0.4f;
        }
    }

    // Emitters: steam vents, welding sparks, rain splashes near the camera.
    int frame_parity = frame_ % 3;
    for (const Placement& vent : world->vents) {
        if ((vent.kind + frame_parity) % 3) continue;
        Particle p = {};
        p.pos = vent.pos + V3(rng_.Range(-0.3f, 0.3f), 0, rng_.Range(-0.3f, 0.3f));
        p.vel = V3(rng_.Range(-0.4f, 0.4f), rng_.Range(1.8f, 3.0f), rng_.Range(-0.4f, 0.4f));
        p.life = rng_.Range(3.0f, 4.5f);
        p.size = 0.6f;
        p.grow = 1.1f;
        p.drag = 0.5f;
        p.gravity = 0.25f;
        p.kind = 2;
        p.r = 150, p.g = 150, p.b = 165, p.a = 70;
        Emit(p, false);
    }
    for (const Placement& emitter : world->sparks) {
        for (int k = 0; k < 5; ++k) {
            Particle p = {};
            p.pos = emitter.pos;
            Vec3 out = V3(sinf(emitter.yaw), 0, cosf(emitter.yaw));
            p.vel = out * rng_.Range(2.0f, 7.0f) + V3(rng_.Range(-3, 3), rng_.Range(-1, 4), rng_.Range(-3, 3));
            p.life = rng_.Range(0.6f, 1.3f);
            p.size = 0.07f;
            p.drag = 0.2f;
            p.gravity = -9.8f;
            p.kind = 1;
            p.r = 255, p.g = 190, p.b = 90, p.a = 255;
            Emit(p, true);
        }
    }
    Vec3 focus = camera.target;
    float ground_y = 0.3f;
    if (camera.eye.y > 30.0f && camera.eye.y < 60.0f) ground_y = 34.0f;
    for (int k = 0; k < 60; ++k) {
        Particle p = {};
        float angle = rng_.Range(0, kTau), radius = sqrtf(rng_.Unit()) * 45.0f;
        p.pos = V3(camera.eye.x + (focus.x - camera.eye.x) * 0.15f + cosf(angle) * radius, ground_y + 0.02f,
                   camera.eye.z + (focus.z - camera.eye.z) * 0.15f + sinf(angle) * radius);
        p.vel = V3(0, rng_.Range(0.5f, 1.4f), 0);
        p.life = rng_.Range(0.15f, 0.3f);
        p.size = 0.05f;
        p.grow = 0.9f;
        p.drag = 3.0f;
        p.gravity = -6.0f;
        p.kind = 0;
        p.r = 170, p.g = 190, p.b = 220, p.a = 150;
        Emit(p, true);
    }
}

void Simulation::SampleClip(const Clip* clip, float t, Quat* rot, Vec3* pos) const {
    float f = fmodf(t * clip->fps, (float)clip->frames);
    if (f < 0) f += (float)clip->frames;
    int i0 = (int)f, i1 = (i0 + 1) % clip->frames;
    float u = f - (float)i0;
    const float* a = &clip->data[(size_t)i0 * kBones * 7];
    const float* b = &clip->data[(size_t)i1 * kBones * 7];
    for (int k = 0; k < kBones; ++k, a += 7, b += 7) {
        rot[k] = QSlerp({a[0], a[1], a[2], a[3]}, {b[0], b[1], b[2], b[3]}, u);
        pos[k] = Lerp(V3(a[4], a[5], a[6]), V3(b[4], b[5], b[6]), u);
    }
}

void Simulation::PoseToPalette(const Quat* rot, const Vec3* pos, Vec3 root, float heading, float* palette,
                               Mat4* model) const {
    const std::vector<Bone>& bones = pack->Bones();
    Mat4 world_bones[kBones];
    for (int b = 0; b < kBones; ++b) {
        Mat4 local = Compose(pos[b], rot[b], V3(1, 1, 1));
        world_bones[b] = bones[(size_t)b].parent >= 0 ? Mul(world_bones[bones[(size_t)b].parent], local) : local;
        Mat4 skin = Mul(world_bones[b], Translation(-bones[(size_t)b].head));
        ToRows(skin, palette + b * 12);
    }
    if (model) *model = Compose(root, QAxis(V3(0, 1, 0), heading), V3(1, 1, 1));
}

void Simulation::Animate(float dt) {
    // Crowd steering with a uniform grid for separation.
    std::fill(cell_head_.begin(), cell_head_.end(), -1);
    auto cell_of = [](Vec3 p) {
        int x = (int)((p.x + kPlaza + 10.0f) / kAgentCell), z = (int)((p.z + kPlaza + 10.0f) / kAgentCell);
        x = x < 0 ? 0 : (x >= kAgentGrid ? kAgentGrid - 1 : x);
        z = z < 0 ? 0 : (z >= kAgentGrid ? kAgentGrid - 1 : z);
        return x * kAgentGrid + z;
    };
    for (int i = 0; i < kCrowd; ++i) {
        int c = cell_of(agents[(size_t)i].pos);
        cell_next_[(size_t)i] = cell_head_[(size_t)c];
        cell_head_[(size_t)c] = i;
    }
    for (int i = 0; i < kCrowd; ++i) {
        Agent& a = agents[(size_t)i];
        Vec3 to = a.target - a.pos;
        to.y = 0;
        float dist = Length(to);
        Vec3 desired = dist > 0.3f ? to * (a.speed_target / dist) : V3(0, 0, 0);
        Vec3 push = V3(0, 0, 0);
        int cx = cell_of(a.pos) / kAgentGrid, cz = cell_of(a.pos) % kAgentGrid;
        for (int x = cx - 1; x <= cx + 1; ++x)
            for (int z = cz - 1; z <= cz + 1; ++z) {
                if (x < 0 || z < 0 || x >= kAgentGrid || z >= kAgentGrid) continue;
                for (int j = cell_head_[(size_t)(x * kAgentGrid + z)]; j >= 0; j = cell_next_[(size_t)j]) {
                    if (j == i) continue;
                    Vec3 d = a.pos - agents[(size_t)j].pos;
                    float d2 = d.x * d.x + d.z * d.z;
                    if (d2 < 1.8f && d2 > 1e-4f) push += V3(d.x, 0, d.z) * (1.2f / d2);
                }
            }
        Vec3 from_hero = a.pos - hero_pos;
        float hd = Length(from_hero);
        if (hd < 3.0f && hd > 1e-3f) push += from_hero * (2.5f / hd);
        Vec3 accel = (desired - a.vel) * 3.0f + push;
        a.vel += accel * dt;
        float speed = Length(a.vel);
        float cap = fmaxf(a.speed_target * 1.2f, 0.4f);
        if (speed > cap) a.vel *= cap / speed, speed = cap;
        a.pos += a.vel * dt;
        a.pos.x = Clamp(a.pos.x, -kPlaza, kPlaza);
        a.pos.z = Clamp(a.pos.z, -kPlaza, kPlaza);
        a.pos.y = 0.3f;
        if (speed > 0.15f) {
            float want = atan2f(a.vel.x, a.vel.z);
            float diff = fmodf(want - a.heading + kPi * 3.0f, kTau) - kPi;
            a.heading += diff * Saturate(dt * 6.0f);
        }
        a.phase += dt * speed / 1.4f;
        a.run += dt * speed / 3.6f;
        a.idle += dt;
    }

    // Poses and skinning palettes on the worker pool.
    jobs_.ParallelFor(kCrowd, 8, [this](int begin, int end) {
        Quat walk_rot[kBones], run_rot[kBones], idle_rot[kBones], rot[kBones];
        Vec3 walk_pos[kBones], run_pos[kBones], idle_pos[kBones], pos[kBones];
        for (int i = begin; i < end; ++i) {
            const Agent& a = agents[(size_t)i];
            float speed = Length(a.vel);
            SampleClip(walk_, a.phase, walk_rot, walk_pos);
            SampleClip(run_, a.run * (run_->frames / run_->fps), run_rot, run_pos);
            SampleClip(idle_, a.idle, idle_rot, idle_pos);
            float run_w = Smooth((speed - 1.8f) / 1.6f), idle_w = 1.0f - Smooth(speed / 0.6f);
            for (int b = 0; b < kBones; ++b) {
                rot[b] = QSlerp(walk_rot[b], run_rot[b], run_w);
                pos[b] = Lerp(walk_pos[b], run_pos[b], run_w);
                rot[b] = QSlerp(rot[b], idle_rot[b], idle_w);
                pos[b] = Lerp(pos[b], idle_pos[b], idle_w);
            }
            PoseToPalette(rot, pos, a.pos, a.heading, &palettes_[(size_t)i * kBones * 12], &agent_models_[(size_t)i]);
        }
    });

    // Hero: idle blended with the scripted gesture, skinned on the CPU like engines without GPU skinning.
    {
        Quat idle_rot[kBones], gesture_rot[kBones], rot[kBones];
        Vec3 idle_pos[kBones], gesture_pos[kBones], pos[kBones];
        SampleClip(idle_, sim_time_, idle_rot, idle_pos);
        SampleClip(gesture_, Clamp(hero_gesture, 0.0f, 0.999f) * (gesture_->frames / gesture_->fps), gesture_rot,
                   gesture_pos);
        float w = Smooth(hero_gesture * 8.0f) * Smooth((1.0f - hero_gesture) * 8.0f);
        for (int b = 0; b < kBones; ++b) {
            rot[b] = QSlerp(idle_rot[b], gesture_rot[b], w);
            pos[b] = Lerp(idle_pos[b], gesture_pos[b], w);
        }
        PoseToPalette(rot, pos, hero_pos, atan2f(hero_facing.x, hero_facing.z), hero_palette_, nullptr);
    }
    const SkinVertex* source = hero_->SkinVertices();
    jobs_.ParallelFor((int)hero_->vertex_count, 512, [this, source](int begin, int end) {
        for (int i = begin; i < end; ++i) {
            const SkinVertex& sv = source[i];
            Vertex& out = hero_vertices_[(size_t)i];
            out = sv.base;
#ifdef BENCH_NEON
            float32x4_t r0 = vdupq_n_f32(0), r1 = vdupq_n_f32(0), r2 = vdupq_n_f32(0);
            for (int k = 0; k < 4; ++k) {
                if (!sv.weights[k]) continue;
                const float* m = hero_palette_ + sv.bones[k] * 12;
                float w = sv.weights[k] * (1.0f / 255.0f);
                r0 = vmlaq_n_f32(r0, vld1q_f32(m), w);
                r1 = vmlaq_n_f32(r1, vld1q_f32(m + 4), w);
                r2 = vmlaq_n_f32(r2, vld1q_f32(m + 8), w);
            }
            float32x4_t p = {sv.base.px, sv.base.py, sv.base.pz, 1.0f};
            float32x4_t n = {sv.base.nx / 127.0f, sv.base.ny / 127.0f, sv.base.nz / 127.0f, 0.0f};
            float32x4_t x = vmulq_f32(r0, p), y = vmulq_f32(r1, p), z = vmulq_f32(r2, p);
            float32x4_t nx = vmulq_f32(r0, n), ny = vmulq_f32(r1, n), nz = vmulq_f32(r2, n);
            float32x2_t sx = vadd_f32(vget_low_f32(x), vget_high_f32(x));
            float32x2_t sy = vadd_f32(vget_low_f32(y), vget_high_f32(y));
            float32x2_t sz = vadd_f32(vget_low_f32(z), vget_high_f32(z));
            out.px = vget_lane_f32(vpadd_f32(sx, sx), 0);
            out.py = vget_lane_f32(vpadd_f32(sy, sy), 0);
            out.pz = vget_lane_f32(vpadd_f32(sz, sz), 0);
            float32x2_t tx = vadd_f32(vget_low_f32(nx), vget_high_f32(nx));
            float32x2_t ty = vadd_f32(vget_low_f32(ny), vget_high_f32(ny));
            float32x2_t tz = vadd_f32(vget_low_f32(nz), vget_high_f32(nz));
            Vec3 normal = Normalize(V3(vget_lane_f32(vpadd_f32(tx, tx), 0), vget_lane_f32(vpadd_f32(ty, ty), 0),
                                       vget_lane_f32(vpadd_f32(tz, tz), 0)));
#else
            float m[12] = {};
            for (int k = 0; k < 4; ++k) {
                const float* bone = hero_palette_ + sv.bones[k] * 12;
                float w = sv.weights[k] * (1.0f / 255.0f);
                for (int j = 0; j < 12; ++j) m[j] += bone[j] * w;
            }
            Vec3 p = V3(sv.base.px, sv.base.py, sv.base.pz);
            Vec3 n = V3(sv.base.nx / 127.0f, sv.base.ny / 127.0f, sv.base.nz / 127.0f);
            out.px = m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3];
            out.py = m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7];
            out.pz = m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11];
            Vec3 normal = Normalize(V3(m[0] * n.x + m[1] * n.y + m[2] * n.z, m[4] * n.x + m[5] * n.y + m[6] * n.z,
                                       m[8] * n.x + m[9] * n.y + m[10] * n.z));
#endif
            out.nx = Q(normal.x), out.ny = Q(normal.y), out.nz = Q(normal.z);
        }
    });
}

void Simulation::UpdateParticles(float dt) {
    auto update = [dt](std::vector<Particle>& pool) {
        return [&pool, dt](int begin, int end) {
            for (int i = begin; i < end; ++i) {
                Particle& p = pool[(size_t)i];
                p.age += dt;
                p.vel.y += p.gravity * dt;
                p.vel *= 1.0f - Saturate(p.drag * dt);
                p.pos += p.vel * dt;
                p.size += p.grow * dt;
                if (p.kind == 1 && p.pos.y < 0.3f && p.vel.y < 0) p.pos.y = 0.3f, p.vel.y *= -0.3f;
            }
        };
    };
    jobs_.ParallelFor((int)additive_.size(), 256, update(additive_));
    jobs_.ParallelFor((int)alpha_.size(), 256, update(alpha_));
    for (std::vector<Particle>* pool : {&additive_, &alpha_}) {
        size_t live = 0;
        for (size_t i = 0; i < pool->size(); ++i)
            if ((*pool)[i].age < (*pool)[i].life) (*pool)[live++] = (*pool)[i];
        pool->resize(live);
    }
}

void Simulation::AssignLights(const Light* lights, Vec3 center, float radius, uint8_t* out) const {
    float best[kLightsPerDraw];
    for (int k = 0; k < kLightsPerDraw; ++k)
        out[k] = 255, best[k] = 0;
    for (int i = 0; i < kLights; ++i) {
        const Light& l = lights[i];
        float level = l.intensity;
        if (level <= 0.01f) continue;
        Vec3 d = l.pos - center;
        float reach = l.radius + radius;
        float d2 = Dot(d, d);
        if (d2 > reach * reach) continue;
        float score = level * (1.0f - d2 / (reach * reach)) * (l.color.x + l.color.y + l.color.z);
        for (int k = 0; k < kLightsPerDraw; ++k) {
            if (score > best[k]) {
                for (int m = kLightsPerDraw - 1; m > k; --m)
                    best[m] = best[m - 1], out[m] = out[m - 1];
                best[k] = score;
                out[k] = (uint8_t)i;
                break;
            }
        }
    }
}

void Simulation::Step(int frame, const float* drones, int drone_count, float aspect, Packet& out) {
    frame_ = frame;
    int loop_frame = frame % kLoopFrames;
    if (loop_frame == 0 && frame > 0) {
        Reset();
        std::string error;
        CallGlobal(lua_, "reset", 0, error);
    }
    loop_frame_ = loop_frame;
    double t0 = NowMs();
    RunScripts(loop_frame);
    double t1 = NowMs();
    float dt = kStep * time_scale;
    sim_time_ += dt;
    Simulate(dt);
    double t2 = NowMs();
    Animate(dt);
    double t3 = NowMs();
    UpdateParticles(dt);
    double t4 = NowMs();
    Build(out, drones, drone_count, aspect);
    double t5 = NowMs();
    out.stage_ms[kStageLua] = (float)(t1 - t0);
    out.stage_ms[kStageSim] = (float)(t2 - t1);
    out.stage_ms[kStageAnim] = (float)(t3 - t2);
    out.stage_ms[kStageParticles] = (float)(t4 - t3);
    out.stage_ms[kStageCull] = (float)(t5 - t4);
    out.lua_kb = LuaKilobytes(lua_);
    if (audio_) audio_->SetBeds(post[kRain], 0.6f);
}

}  // namespace bench
