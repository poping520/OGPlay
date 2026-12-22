#include "sim.h"

#include <time.h>

#include <algorithm>

#include "audio.h"

namespace bench {

lua_State* CreateLua(Simulation* sim);
bool RunChunk(lua_State* L, const std::vector<uint8_t>& code, const std::string& name, std::string& error);
bool CallGlobal(lua_State* L, const char* function, int argument, std::string& error);
int LuaKilobytes(lua_State* L);

namespace {

constexpr int kHumanBones = 21;
constexpr int kMaxBones = 24;
constexpr int kActors = kFighters + kDrones + kMissiles;

double NowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int8_t Q(float v) {
    return (int8_t)(int)(Clamp(v, -1.0f, 1.0f) * 127.0f + (v < 0 ? -0.5f : 0.5f));
}

const Vec3 kCarColors[] = {{0.75f, 0.76f, 0.78f}, {0.62f, 0.10f, 0.05f}, {0.08f, 0.22f, 0.40f}, {0.80f, 0.55f, 0.16f},
                           {0.10f, 0.38f, 0.40f}, {0.85f, 0.83f, 0.78f}, {0.16f, 0.17f, 0.20f}, {0.45f, 0.50f, 0.55f}};
const Vec3 kJackets[] = {{0.70f, 0.66f, 0.58f}, {0.10f, 0.24f, 0.34f}, {0.52f, 0.12f, 0.08f}, {0.08f, 0.32f, 0.30f},
                         {0.12f, 0.12f, 0.15f}, {0.66f, 0.42f, 0.12f}, {0.75f, 0.75f, 0.75f}, {0.28f, 0.22f, 0.36f}};
const char* const kScripts[] = {"traffic.lua", "crowd.lua", "battle.lua", "director.lua", "main.lua"};

}  // namespace

bool Simulation::Init(AAssetManager* assets, const Pack* pack_in, const World* world_in, Audio* audio,
                      std::string& error) {
    pack = pack_in;
    world = world_in;
    audio_ = audio;
    bool complete = true;
    auto mesh = [&](const std::string& name) {
        const Mesh* found = pack->FindMesh(name.c_str());
        if (!found) complete = false, error = "scene pack lacks " + name;
        return found;
    };
    auto levels = [&](const std::string& name, const Mesh** out) {
        out[0] = mesh(name + "_0"), out[1] = mesh(name + "_1");
    };
    auto clip = [&](const char* name) {
        const Clip* found = pack->FindClip(name);
        if (!found) complete = false, error = std::string("scene pack lacks clip ") + name;
        return found;
    };
    for (int i = 0; i < 3; ++i) {
        levels("car" + std::to_string(i), car_meshes_[i]);
        levels("citizen" + std::to_string(i), citizen_meshes_[i]);
    }
    levels("interceptor", interceptor_), levels("raider", raider_), levels("liner", liner_), levels("ship", ship_);
    drone_ = mesh("drone_0"), missile_ = mesh("missile_0"), crate_ = mesh("crate_0"), mech_ = mesh("mech");
    for (int i = 0; i < kBridgeSections; ++i)
        sections_[i] = mesh("section" + std::to_string(i));
    for (int i = 0; i < 6; ++i)
        debris_[i] = mesh("slab" + std::to_string(i)), debris_[6 + i] = mesh("shard" + std::to_string(i));
    walk_ = clip("walk"), run_ = clip("run"), idle_ = clip("idle"), look_up_ = clip("look_up"), point_ = clip("point");
    mech_clips_[0] = clip("mech_kneel"), mech_clips_[1] = clip("mech_launch"), mech_clips_[2] = clip("mech_fly");
    human_ = pack->FindSkeleton("human"), mech_bones_ = pack->FindSkeleton("mech");
    if (!complete) return false;
    if (!human_ || human_->bones.size() != kHumanBones || !mech_bones_ || mech_bones_->bones.size() > kMaxBones) {
        error = "scene pack skeletons do not match";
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
    if (!codegen.Init(kActors)) {
        error = "cannot map memory for generated code";
        return false;
    }
    if (!physics.Init(*pack, *world, error)) return false;
    std::vector<const Instance*> plaza_parts, terrace_parts;
    for (const Instance& instance : world->landmarks) {
        const std::string& name = instance.near_mesh->name;
        if (name == "plaza_0" || name == "platform_0" || name == "lamp_0" || name == "bench_0")
            plaza_parts.push_back(&instance);
        if (name == "terrace_0") terrace_parts.push_back(&instance);
    }
    if (!plaza.Init(plaza_parts, kPlazaCenter + V3(-150, 0, 260), 130, kPlazaCrowd, error) ||
        !terrace.Init(terrace_parts, kTerraceCenter + V3(0, 0, -175), 45, kTerraceCrowd, error))
        return false;

    vehicles.resize(kCars);
    citizens.resize(kCitizens);
    fighters.resize(kFighters);
    missiles.resize(kMissiles);
    swarm.resize(kDrones);
    steer_.resize(kActors * kInSlots * 4);
    palettes_.resize((size_t)kCitizens * kHumanBones * 12);
    citizen_models_.resize(kCitizens);
    // Cloud banks that the drifting deck does not cover: wisps between the towers and the bank the
    // mothership breaks through.
    Rng rng(0xC10D5);
    static const float kWisps[][5] = {{-150, -60, 34, 120, 0.9f}, {160, -40, 30, 130, 0.9f}, {30, 20, 26, 110, 0.75f},
                                      {-60, 120, 58, 160, 0.55f}, {200, 190, 70, 220, 0.6f}, {-260, 190, 64, 240, 0.6f},
                                      {-150, -300, 40, 90, 0.9f}, {75, -300, 34, 95, 0.9f}};
    for (const auto& w : kWisps)
        fixed_clouds_.push_back({kSetCity, V3(w[0] * 10, w[2] * 10, -w[1] * 10), w[3] * 10, w[4], rng.Int(6)});
    for (int i = 0; i < 64; ++i) {
        float side = i & 1 ? 1.0f : -1.0f;
        fixed_clouds_.push_back({kSetDescent,
                                 V3(60 + side * rng.Range(3300, 4700), rng.Range(2150, 3300), -rng.Range(4200, 10500)),
                                 rng.Range(900, 2100), rng.Range(0.35f, 0.8f), rng.Int(6)});
    }
    for (int i = 0; i < 26; ++i)
        fixed_clouds_.push_back({kSetDescent,
                                 V3(rng.Range(-4200, 4200), rng.Range(2000, 3300), -rng.Range(10800, 13000)),
                                 rng.Range(1400, 3000), rng.Range(0.5f, 0.9f), rng.Int(6)});
    for (int i = 0; i < 9; ++i)
        fixed_clouds_.push_back({kSetDescent, V3(rng.Range(-2600, 2600), rng.Range(1960, 2120), -rng.Range(3300, 7000)),
                                 rng.Range(600, 1200), rng.Range(0.25f, 0.5f), rng.Int(6)});

    lua_ = CreateLua(this);
    for (auto& script : scripts_)
        if (!RunChunk(lua_, script.second, script.first, error)) return false;
    jobs_.Start(kWorkers);
    Reset();
    std::string lua_error;
    if (!CallGlobal(lua_, "reset", 0, lua_error)) {
        error = "lua reset: " + lua_error;
        return false;
    }
    return true;
}

void Simulation::Reset() {
    rng_ = Rng(0xC0FFEEu);
    sim_time_ = 0;
    prev_shot_ = -1;
    shake_ = blast_ = 0;
    set = kSetCity;
    for (float& p : post)
        p = 0;
    beam = {};
    shield_level = 0;
    ship_scale = 0;
    for (int i = 0; i < kCars; ++i) {
        Vehicle& v = vehicles[(size_t)i];
        v.lane = i % (int)world->lanes.size();
        const Lane& lane = world->lanes[(size_t)v.lane];
        v.s = lane.total * (float)i / kCars + rng_.Range(-10, 10);
        v.sublane = rng_.Int(3) - 1;
        v.model = rng_.Int(3);
        v.speed = rng_.Range(55, 80);
        v.accel = 0;
        v.lateral = v.sublane * 16.0f;
        v.bank = 0;
        v.leader = -1;
        v.tint = kCarColors[rng_.Int(8)];
        v.pos = lane.Eval(v.s, &v.forward);
    }
    vehicles[0].s = 5200, vehicles[0].model = 1, vehicles[0].tint = V3(0.85f, 0.5f, 0.1f);

    codegen.Reset();
    physics.Reset();
    plaza.Reset(0x5151);
    terrace.Reset(0x2323);
    for (int i = 0; i < kCitizens; ++i) {
        Citizen& c = citizens[(size_t)i];
        c.pos = i < kPlazaCrowd ? plaza.Position(i) : terrace.Position(i - kPlazaCrowd);
        c.speed = 0;
        c.heading = rng_.Range(0, kTau), c.face = -1e9f;
        c.phase = rng_.Unit(), c.run = rng_.Unit(), c.idle = rng_.Range(0, 4);
        c.gesture = 0, c.gesture_weight = 0;
        c.tint = kJackets[rng_.Int(8)];
    }
    for (int i = 0; i < kFighters; ++i) {
        Fighter& f = fighters[(size_t)i];
        f = {};
        f.up = V3(0, 1, 0);
        f.target = -1;
        Spawn(i, V3(rng_.Range(-2500, 2500), rng_.Range(900, 1600), rng_.Range(-2500, 2500)), rng_.Direction() * 120);
    }
    for (Missile& m : missiles)
        m = {};
    for (int i = 0; i < kDrones; ++i)
        swarm[(size_t)i] = {kPlazaCenter + V3(0, 120, 0), V3(0, 1, 0), 40, 0};
    for (Mech& m : mechs)
        m = {};
    particles_.clear(), styles_.clear(), sparks_.clear();
}

void Simulation::RunScripts(int loop_frame) {
    events.clear();
    std::string error;
    if (!CallGlobal(lua_, "update", loop_frame, error)) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            LogError(("lua: " + error).c_str());
        }
        post[kTitle] = -1;  // Shown by the HUD as a script failure.
    }
}

void Simulation::MoveVehicles(float dt) {
    // Sort each lane by distance and record the leader, which the traffic script follows.
    const std::vector<Lane>& lanes = world->lanes;
    for (size_t lane = 0; lane < lanes.size(); ++lane) {
        order_.clear();
        for (int i = 0; i < kCars; ++i)
            if (vehicles[(size_t)i].lane == (int)lane) order_.push_back(i);
        std::sort(order_.begin(), order_.end(),
                  [&](int a, int b) { return vehicles[(size_t)a].s < vehicles[(size_t)b].s; });
        for (size_t k = 0; k < order_.size(); ++k) {
            Vehicle& v = vehicles[(size_t)order_[k]];
            v.leader = -1;
            for (size_t n = 1; n < order_.size() && n < 6; ++n) {
                int other = order_[(k + n) % order_.size()];
                if (vehicles[(size_t)other].sublane == v.sublane) {
                    v.leader = other;
                    break;
                }
            }
        }
    }
    for (Vehicle& v : vehicles) {
        const Lane& lane = lanes[(size_t)v.lane];
        v.speed = Clamp(v.speed + v.accel * dt, 0, 170);
        v.s = fmodf(v.s + v.speed * dt, lane.total);
        float old_lateral = v.lateral;
        v.lateral += (v.sublane * 16.0f - v.lateral) * Saturate(dt * 1.2f);
        Vec3 tangent, ahead, center = lane.Eval(v.s, &tangent);
        lane.Eval(v.s + 60, &ahead);
        v.forward = Normalize(v.forward + (Normalize(tangent + ahead) - v.forward) * Saturate(dt * 5));
        Vec3 right = Normalize(Cross(v.forward, V3(0, 1, 0)));
        float turn = Dot(Cross(tangent, ahead), V3(0, 1, 0));
        v.bank += (Clamp(-turn * 2 + (v.lateral - old_lateral) * 0.9f, -0.8f, 0.8f) - v.bank) * Saturate(dt * 3);
        v.pos = center + right * v.lateral + V3(0, 3.0f * sinf(sim_time_ * 0.9f + v.s * 0.01f), 0);
    }
}

void Simulation::Spawn(int index, Vec3 pos, Vec3 vel) {
    Fighter& f = fighters[(size_t)index];
    f.pos = pos;
    f.vel = vel;
    f.goal = pos + vel * 4;
    f.axis = V3(0, 1, 0);
    f.speed = fmaxf(Length(vel), 60);
    f.phase = f.lead = f.bank = 0;
    f.health = 1;
    f.target = -1;
}

void Simulation::Fire(int index) {
    const Fighter& f = fighters[(size_t)index];
    if (f.health <= 0) return;
    Vec3 forward = Normalize(f.vel);
    Vec3 right = Normalize(Cross(forward, f.up));
    Vec3 color = index & 1 ? V3(5, 0.7f, 0.2f) : V3(0.6f, 3.2f, 5);
    for (int side = -1; side <= 1; side += 2)
        AddSpark(f.pos + forward * 16 + right * (side * 6.0f), f.vel + forward * 900, color, 0.9f, 0.55f, 0);
}

bool Simulation::Launch(int from, int target) {
    for (Missile& m : missiles) {
        if (m.life > 0) continue;
        const Fighter& f = fighters[(size_t)from];
        m.pos = f.pos - f.up * 2;
        m.vel = f.vel * 0.9f - f.up * 18;
        m.target = target;
        m.life = 5;
        if (audio_) audio_->Trigger(kSoundMissile, 0.25f, rng_.Range(0.9f, 1.2f), rng_.Range(-0.6f, 0.6f));
        return true;
    }
    return false;
}

void Simulation::Fly(float dt) {
    auto block = [this](int actor) { return &steer_[(size_t)actor * kInSlots * 4]; };
    auto put = [](float* at, int slot, Vec3 v, float w) {
        at[slot * 4] = v.x, at[slot * 4 + 1] = v.y, at[slot * 4 + 2] = v.z, at[slot * 4 + 3] = w;
    };
    for (int i = 0; i < kFighters; ++i) {
        Fighter& f = fighters[(size_t)i];
        float speed = Length(f.vel);
        Vec3 forward = speed > 1 ? f.vel * (1 / speed) : V3(0, 0, 1);
        if (f.health <= 0) {  // Shot down: spin into the clouds.
            f.vel.y -= 30 * dt;
            f.pos += f.vel * dt;
            f.bank += 5 * dt;
            f.up = Normalize(QRotate(QAxis(forward, 5 * dt), f.up));
            continue;
        }
        Vec3 goal = f.goal, goal_vel = V3(0, 0, 0);
        if (f.target >= 0) goal = fighters[(size_t)f.target].pos, goal_vel = fighters[(size_t)f.target].vel;
        // Feel ahead for towers and keep clear of the other pilots.
        Vec3 avoid = V3(0, 0, 0), normal;
        float reach = 160 + speed * 2.2f;
        float clear = physics.CastRay(f.pos, forward, reach, &normal);
        if (clear < reach) {
            Vec3 away = normal - forward * Dot(normal, forward);
            avoid +=
                (Length(away) > 0.05f ? Normalize(away) : V3(0, 1, 0)) * (420 * (1 - clear / reach)) + V3(0, 60, 0);
        }
        for (int j = 0; j < kFighters; ++j) {
            Vec3 d = f.pos - fighters[(size_t)j].pos;
            float d2 = Dot(d, d);
            if (j != i && d2 < 3600 && d2 > 0.01f) avoid += d * (160 / sqrtf(d2) / (1 + sqrtf(d2) * 0.1f));
        }
        if (f.pos.y < 380 && set != kSetBridge) avoid.y += (380 - f.pos.y) * 1.5f;
        float* in = block(i);
        put(in, kInPos, f.pos, 0), put(in, kInVel, f.vel, f.speed);
        put(in, kInGoal, goal, f.lead), put(in, kInGoalVel, goal_vel, 0);
        put(in, kInAxis, f.axis, f.phase), put(in, kInAvoid, avoid, 0);
        float out[3];
        codegen.Steer(i, in, out);
        Vec3 accel = V3(out[0], out[1], out[2]);
        float size = Length(accel);
        if (size > 260) accel *= 260 / size;
        f.vel += accel * dt;
        float now = Length(f.vel);
        if (now < f.speed * 0.6f && now > 1) f.vel *= f.speed * 0.6f / now;
        f.pos += f.vel * dt;
        // Bank into the turn: lift points along the lateral acceleration.
        Vec3 lift = accel - forward * Dot(accel, forward) + V3(0, 70, 0);
        f.up = Normalize(f.up + (Normalize(lift) - f.up) * Saturate(dt * 4));
    }
    for (int i = 0; i < kDrones; ++i) {
        const Swarm& s = swarm[(size_t)i];
        const Body& b = physics.drones[(size_t)i];
        float* in = block(kFighters + i);
        put(in, kInPos, b.pos, 0), put(in, kInVel, b.vel, s.speed);
        put(in, kInGoal, s.goal, 0), put(in, kInGoalVel, V3(0, 0, 0), 0);
        put(in, kInAxis, s.axis, s.phase), put(in, kInAvoid, V3(0, 0, 0), 0);
        float out[3];
        codegen.Steer(kFighters + i, in, out);
        physics.PushDrone(i, V3(out[0], out[1], out[2]));
    }
    for (int i = 0; i < kMissiles; ++i) {
        Missile& m = missiles[(size_t)i];
        if (m.life <= 0) continue;
        m.life -= dt;
        Fighter& target = fighters[(size_t)m.target];
        float* in = block(kFighters + kDrones + i);
        put(in, kInPos, m.pos, 0), put(in, kInVel, m.vel, 330);
        put(in, kInGoal, target.pos, 0.25f), put(in, kInGoalVel, target.vel, 0);
        put(in, kInAxis, Normalize(V3(sinf(i * 2.4f + sim_time_ * 5), cosf(i * 2.4f + sim_time_ * 5), 0)),
            Saturate(m.life * 0.3f));
        put(in, kInAvoid, V3(0, 0, 0), 0);
        float out[3];
        codegen.Steer(kFighters + kDrones + i, in, out);
        m.vel += V3(out[0], out[1], out[2]) * dt;
        m.pos += m.vel * dt;
        if (Length(m.pos - target.pos) < 22 || m.life <= 0) {
            bool hit = m.life > 0 && target.health > 0;
            if (hit) target.health -= 0.55f;
            events.push_back({0, m.pos, hit && target.health <= 0 ? 0.55f : 0.25f});
            m.life = 0;
        }
    }
}

void Simulation::MoveCitizens(float dt) {
    plaza.Update(dt);
    terrace.Update(dt);
    for (int i = 0; i < kCitizens; ++i) {
        Citizen& c = citizens[(size_t)i];
        bool on_plaza = i < kPlazaCrowd;
        c.pos = on_plaza ? plaza.Position(i) : terrace.Position(i - kPlazaCrowd);
        Vec3 vel = on_plaza ? plaza.Velocity(i) : terrace.Velocity(i - kPlazaCrowd);
        c.speed = sqrtf(vel.x * vel.x + vel.z * vel.z);
        float want = c.speed > 0.2f ? atan2f(vel.x, vel.z) : c.face;
        if (want > -1e8f) {
            float diff = fmodf(want - c.heading + kPi * 5, kTau) - kPi;
            c.heading += diff * Saturate(dt * 6);
        }
        c.phase += dt * c.speed / 1.4f;
        c.run += dt * c.speed / 3.6f;
        c.idle += dt;
        float weight = c.gesture && c.speed < 0.3f ? 1.0f : 0.0f;
        c.gesture_weight += (weight - c.gesture_weight) * Saturate(dt * 3);
    }
}

void Simulation::RunEvents() {
    for (size_t i = 0; i < events.size(); ++i) {
        const Event e = events[i];
        if (e.kind == 0 || e.kind == 2) Explode(e.pos, e.strength);
        if (e.kind == 2) physics.Collapse(e.pos);
        if (e.kind == 1) {
            for (int k = 0; k < 60; ++k)
                AddSpark(e.pos, rng_.Direction() * rng_.Range(8, 45) * e.strength, V3(5, 2.6f, 0.9f),
                         rng_.Range(0.4f, 1.3f), 0.12f * e.strength, -9.8f);
            if (audio_) audio_->Trigger(kSoundSparks, 0.4f * e.strength, 1, 0);
        }
        if (e.kind == 3 && audio_)
            audio_->Trigger((Sound)lrintf(e.pos.x), e.strength, e.pos.y > 0 ? e.pos.y : 1.0f, e.pos.z);
    }
}

void Simulation::Smoke(Vec3 pos, Vec3 vel, float size, float life, bool fire, float alpha) {
    if ((int)particles_.size() >= kMaxSprites - 900) return;
    SpriteParticle p = {};
    p.pos = pos, p.vel = vel;
    p.life = life;
    p.size = size;
    p.grow = size * (fire ? 0.9f : 0.6f);
    p.drag = fire ? 1.6f : 1.1f;
    p.lift = fire ? 6.0f : 3.0f;
    p.spin = rng_.Range(-0.4f, 0.4f);
    p.angle = rng_.Range(0, kTau);
    particles_.push_back(p);
    float tone = rng_.Range(0.8f, 1.25f);
    styles_.push_back({(uint8_t)((fire ? 8 : 6) + rng_.Int(2)),
                       fire ? V3(6, 5.2f, 3.2f) : Lerp(look.sun_color * (0.33f * tone), look.warm * 0.1f, 0.3f),
                       fire ? V3(0.10f, 0.03f, 0.015f) : (look.cool * 0.05f + V3(0.018f, 0.015f, 0.014f)) * tone,
                       alpha});
}

void Simulation::AddSpark(Vec3 pos, Vec3 vel, Vec3 color, float life, float width, float gravity) {
    if ((int)sparks_.size() < kMaxSparks) sparks_.push_back({pos, vel, color, 0, life, width, gravity});
}

void Simulation::Explode(Vec3 pos, float strength) {
    blast_ = fmaxf(blast_, fminf(strength, 1.5f));
    blast_pos_ = pos;
    float near_camera = Saturate(1.2f - Length(pos - camera.eye) / (900 * strength + 300));
    shake_ = fmaxf(shake_, fminf(strength, 1.4f) * near_camera);
    float s = 26 * strength;
    int count = (int)(8 + 40 * fminf(strength, 2));
    for (int i = 0; i < count; ++i) {
        Vec3 dir = rng_.Direction();
        Smoke(pos + dir * (s * 1.4f * rng_.Unit()), dir * (s * rng_.Range(0.5f, 2.6f)) + V3(0, s * 0.4f, 0),
              s * rng_.Range(0.9f, 1.9f), rng_.Range(0.9f, 2.0f), true, 1);
    }
    for (int i = 0; i < count; ++i) {
        Vec3 dir = rng_.Direction();
        Smoke(pos + dir * (s * 1.8f * rng_.Unit()), dir * (s * rng_.Range(0.6f, 2.8f)) + V3(0, s * 0.7f, 0),
              s * rng_.Range(1.1f, 2.3f), rng_.Range(2.5f, 5.0f), false, 0.85f);
    }
    for (int i = 0; i < 40 + (int)(200 * fminf(strength, 2)); ++i)
        AddSpark(pos, rng_.Direction() * (s * rng_.Range(1.2f, 9)), V3(5.5f, 2.8f, 0.9f), rng_.Range(0.5f, 2.4f),
                 0.16f + 0.5f * strength * rng_.Unit(), -14);
    physics.Blast(pos, 260 * strength + 60, 60 * fminf(strength, 1.2f));
    if (audio_)
        audio_->Trigger(kSoundExplosion, Saturate(strength) * (0.25f + 0.75f * near_camera), 1.3f - 0.4f * strength, 0);
}

void Simulation::EmitTrails() {
    for (const Missile& m : missiles)
        if (m.life > 0) Smoke(m.pos, m.vel * 0.05f + rng_.Direction() * 2, 3.2f, 1.6f, false, 0.5f);
    for (int i = 0; i < kFighters; ++i)
        if (fighters[(size_t)i].health <= 0 && fighters[(size_t)i].pos.y > -100) {
            Smoke(fighters[(size_t)i].pos, rng_.Direction() * 6, 8, 2.4f, false, 0.85f);
            if (frame_ & 1) Smoke(fighters[(size_t)i].pos, rng_.Direction() * 6, 7, 0.6f, true, 1);
        }
    for (int i = 0; i < kFragments; i += 7) {  // Every seventh fragment burns.
        const Body& b = physics.fragments[(size_t)i];
        if (!b.active || b.pos.y < -200 || (frame_ + i) % 3) continue;
        Smoke(b.pos, rng_.Direction() * 4, 21, 2.8f, false, 0.8f);
        Smoke(b.pos - b.vel * 0.025f, rng_.Direction() * 4, 19, 2.6f, false, 0.8f);
        Smoke(b.pos, b.vel * 0.7f, 15, 0.5f, true, 1);
    }
    for (int i = 0; i < kMechs; ++i) {
        const Mech& m = mechs[i];
        if (m.thrust <= 0.02f) continue;
        Quat turn = QMul(QAxis(V3(0, 1, 0), m.yaw), QAxis(V3(1, 0, 0), m.pitch));
        for (int k = 0; k < 4; ++k) {
            Vec3 nozzle =
                m.pos + QRotate(turn, k < 2 ? V3(k ? 2.4f : -2.4f, 19.6f, -4) : V3(k & 1 ? 3.1f : -3.1f, 3, -2.8f));
            Vec3 down = QRotate(turn, V3(rng_.Range(-0.1f, 0.1f), -1, rng_.Range(-0.1f, 0.1f)));
            if ((frame_ + k) % 2 == 0)
                AddSpark(nozzle + down * 16, down * rng_.Range(60, 130), V3(1.2f, 2.6f, 5) * m.thrust, 0.3f, 0.3f, 0);
            float height = nozzle.y - kPlazaCenter.y;
            if (k < 2 && height > 0 && height < 170 && set == kSetCity) {  // Dust ring on the pad.
                float a = rng_.Range(0, kTau);
                Vec3 out = V3(cosf(a), 0.05f, sinf(a));
                Smoke(V3(nozzle.x, kPlazaCenter.y + 3, nozzle.z) + out * rng_.Range(4, 18),
                      out * rng_.Range(35, 85) * m.thrust, 9, rng_.Range(1.2f, 2.6f), false,
                      0.35f * (1 - height / 170));
            }
        }
    }
    if (beam.level > 0.3f) {
        Vec3 axis = Normalize(beam.to - beam.from);
        for (int k = 0; k < 3; ++k)
            AddSpark(beam.to, rng_.Direction() * rng_.Range(40, 190) - axis * 60, V3(6, 2.2f, 0.6f),
                     rng_.Range(0.3f, 0.9f), 0.9f, -20);
    }
}

void Simulation::UpdateParticles(float dt) {
    // The integrator is generated for the fixed step, so dt only drives the sparks.
    jobs_.ParallelFor((int)particles_.size(), 256,
                      [this](int begin, int end) { codegen.Integrate(&particles_[(size_t)begin], end - begin); });
    size_t live = 0;
    for (size_t i = 0; i < particles_.size(); ++i) {
        if (particles_[i].age >= particles_[i].life) continue;
        if (live != i) particles_[live] = particles_[i], styles_[live] = styles_[i];
        ++live;
    }
    particles_.resize(live), styles_.resize(live);
    live = 0;
    for (size_t i = 0; i < sparks_.size(); ++i) {
        Spark& s = sparks_[i];
        s.age += dt;
        if (s.age >= s.life) continue;
        s.vel.y += s.gravity * dt;
        s.pos += s.vel * dt;
        if (live != i) sparks_[live] = s;
        ++live;
    }
    sparks_.resize(live);
    blast_ *= 0.94f;
    shake_ *= 0.96f;
}

void Simulation::SampleClip(const Clip* clip, float t, Quat* rot, Vec3* pos) const {
    float f = fmodf(t * clip->fps, (float)clip->frames);
    if (f < 0) f += (float)clip->frames;
    int i0 = (int)f, i1 = (i0 + 1) % clip->frames;
    float u = f - (float)i0;
    const float* a = &clip->data[(size_t)i0 * clip->bones * 7];
    const float* b = &clip->data[(size_t)i1 * clip->bones * 7];
    for (int k = 0; k < clip->bones; ++k, a += 7, b += 7) {
        rot[k] = QSlerp({a[0], a[1], a[2], a[3]}, {b[0], b[1], b[2], b[3]}, u);
        pos[k] = Lerp(V3(a[4], a[5], a[6]), V3(b[4], b[5], b[6]), u);
    }
}

void Simulation::PoseToPalette(const Skeleton& skeleton, const Quat* rot, const Vec3* pos, float* palette) const {
    Mat4 bones[kMaxBones];
    for (size_t b = 0; b < skeleton.bones.size(); ++b) {
        const Bone& bone = skeleton.bones[b];
        Mat4 local = Compose(pos[b], rot[b], V3(1, 1, 1));
        bones[b] = bone.parent >= 0 ? Mul(bones[bone.parent], local) : local;
        ToRows(Mul(bones[b], Translation(-bone.head)), palette + b * 12);
    }
}

void Simulation::Animate(float dt) {
    (void)dt;
    jobs_.ParallelFor(kCitizens, 6, [this](int begin, int end) {
        Quat rot[kHumanBones], other[kHumanBones];
        Vec3 pos[kHumanBones], other_pos[kHumanBones];
        auto blend = [&](const Clip* clip, float time, float weight) {
            if (weight <= 0.01f) return;
            SampleClip(clip, time, other, other_pos);
            for (int b = 0; b < kHumanBones; ++b) {
                rot[b] = QSlerp(rot[b], other[b], weight);
                pos[b] = Lerp(pos[b], other_pos[b], weight);
            }
        };
        for (int i = begin; i < end; ++i) {
            const Citizen& c = citizens[(size_t)i];
            citizen_models_[(size_t)i] = Compose(c.pos, QAxis(V3(0, 1, 0), c.heading), V3(1, 1, 1));
            // Undrawn people keep their pose, distant ones are animated on every other frame.
            float distance = Length(c.pos - camera.eye);
            if (distance > kCitizenDrawDistance || (distance > 60 && ((i + frame_) & 1) && loop_frame_ % 300)) continue;
            SampleClip(walk_, c.phase, rot, pos);
            blend(run_, c.run * (run_->frames / run_->fps), Smooth((c.speed - 1.9f) / 1.4f));
            blend(idle_, c.idle, 1 - Smooth(c.speed / 0.6f));
            blend(c.gesture == 2 ? point_ : look_up_, c.idle, c.gesture_weight);
            PoseToPalette(*human_, rot, pos, &palettes_[(size_t)i * kHumanBones * 12]);
        }
    });
}

// The mechs are skinned on the CPU, as engines did for characters beyond the uniform limit.
void Simulation::SkinMech(int index, Vertex* target) {
    const Mech& m = mechs[index];
    Quat rot[kMaxBones];
    Vec3 pos[kMaxBones];
    const Clip* clip = mech_clips_[m.clip];
    float end = (float)(clip->frames - 1) / clip->fps;
    SampleClip(clip, m.clip == 1 ? Clamp(m.clip_time, 0, end * 0.999f) : m.clip_time, rot, pos);
    if (m.clip == 2 && m.clip_time < 1) {  // Ease out of the launch pose.
        Quat from[kMaxBones];
        Vec3 from_pos[kMaxBones];
        SampleClip(mech_clips_[1], end * 0.99f, from, from_pos);
        for (size_t b = 0; b < mech_bones_->bones.size(); ++b) {
            rot[b] = QSlerp(from[b], rot[b], Smooth(m.clip_time));
            pos[b] = Lerp(from_pos[b], pos[b], Smooth(m.clip_time));
        }
    }
    float palette[kMaxBones * 12];
    PoseToPalette(*mech_bones_, rot, pos, palette);
    const SkinVertex* source = mech_->SkinVertices();
    jobs_.ParallelFor((int)mech_->vertex_count, 1024, [&](int begin, int finish) {
        for (int i = begin; i < finish; ++i) {
            const SkinVertex& sv = source[i];
            Vertex& out = target[i];
            out = sv.base;
            float blended[12] = {};
            const float* r = palette + sv.bones[0] * 12;
            if (sv.weights[0] != 255) {
                for (int k = 0; k < 4 && sv.weights[k]; ++k) {
                    const float* bone = palette + sv.bones[k] * 12;
                    float w = sv.weights[k] * (1.0f / 255.0f);
                    for (int j = 0; j < 12; ++j)
                        blended[j] += bone[j] * w;
                }
                r = blended;
            }
            Vec3 p = V3(sv.base.px, sv.base.py, sv.base.pz);
            Vec3 n = V3(sv.base.nx, sv.base.ny, sv.base.nz);
            out.px = r[0] * p.x + r[1] * p.y + r[2] * p.z + r[3];
            out.py = r[4] * p.x + r[5] * p.y + r[6] * p.z + r[7];
            out.pz = r[8] * p.x + r[9] * p.y + r[10] * p.z + r[11];
            Vec3 normal = V3(r[0] * n.x + r[1] * n.y + r[2] * n.z, r[4] * n.x + r[5] * n.y + r[6] * n.z,
                             r[8] * n.x + r[9] * n.y + r[10] * n.z);
            if (r == blended) normal = Normalize(normal);
            out.nx = Q(normal.x), out.ny = Q(normal.y), out.nz = Q(normal.z);
        }
    });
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
    sim_time_ += kStep;
    MoveVehicles(kStep);
    Fly(kStep);
    MoveCitizens(kStep);
    double t2 = NowMs();
    RunEvents();
    physics.Step(kStep);
    double t3 = NowMs();
    Animate(kStep);
    out.mech_vertices.clear();
    for (int i = 0; i < kMechs; ++i) {
        // BuildActors draws no mech that is skipped here: close and in front, or in the dynamic shadow map.
        const Vec3 center = mechs[i].pos + V3(0, 17, 0), to = center - camera.eye;
        const bool front = Length(to) < 700 && Dot(to, Normalize(camera.target - camera.eye)) > -24;
        mechs[i].skinned = set == kSetCity && (front || Length(center - focus) < focus_radius * 1.3f + 20);
        if (!mechs[i].skinned) continue;
        out.mech_vertices.resize((size_t)kMechs * mech_->vertex_count);
        SkinMech(i, &out.mech_vertices[(size_t)i * mech_->vertex_count]);
    }
    double t4 = NowMs();
    EmitTrails();
    UpdateParticles(kStep);
    double t5 = NowMs();
    Build(out, drones, drone_count, aspect);
    double t6 = NowMs();
    out.stage_ms[kStageLua] = (float)(t1 - t0);
    out.stage_ms[kStageAi] = (float)(t2 - t1);
    out.stage_ms[kStagePhysics] = (float)(t3 - t2);
    out.stage_ms[kStageAnim] = (float)(t4 - t3);
    out.stage_ms[kStageParticles] = (float)(t5 - t4);
    out.stage_ms[kStageCull] = (float)(t6 - t5);
    out.lua_kb = LuaKilobytes(lua_);
    out.bodies = physics.ActiveBodies();
    out.patches = codegen.TakePatches();
    if (audio_) audio_->SetBeds(Saturate(0.35f + camera.eye.y * 0.0003f), beam.level);
}

double Simulation::RunSuite(int suite) {
    Reset();
    std::string error;
    CallGlobal(lua_, "reset", 0, error);
    double start = 0;
    switch (suite) {
    case kSuiteScript:
        start = NowMs();
        for (int i = 0; i < 240; ++i)
            RunScripts(i);
        break;
    case kSuitePhysics:
        physics.Collapse(V3(40, 720, -510));
        start = NowMs();
        for (int i = 0; i < 120; ++i)
            physics.Step(kStep);
        break;
    case kSuiteCrowd:
        for (int i = 0; i < kPlazaCrowd; ++i)
            plaza.Walk(i, kPlazaCenter.x - 150 + rng_.Range(-60, 60), kPlazaCenter.z + 260 + rng_.Range(-60, 60), 1.4f);
        start = NowMs();
        for (int i = 0; i < 240; ++i)
            plaza.Update(kStep);
        break;
    case kSuiteAnimation: {
        std::vector<Vertex> vertices(mech_->vertex_count);
        camera.eye = kPlazaCenter;
        start = NowMs();
        for (int i = 0; i < 120; ++i) {
            for (Citizen& c : citizens)
                c.phase += 0.02f, c.idle += 0.02f;
            Animate(kStep);
            SkinMech(0, vertices.data());
        }
        break;
    }
    case kSuiteParticles:
        start = NowMs();
        for (int i = 0; i < 240; ++i) {
            if (i % 40 == 0) Explode(kPlazaCenter, 1);
            UpdateParticles(kStep);
        }
        break;
    case kSuiteCodegen: {
        // Generated kernels called while their stubs are patched at the rate games rebind behaviours.
        float in[kInSlots * 4], out[3] = {};
        for (int i = 0; i < kInSlots * 4; ++i)
            in[i] = 1 + 0.5f * i;
        start = NowMs();
        for (int i = 0; i < 400000; ++i) {
            if (i % 64 == 0) codegen.SetBehaviour(i / 64 % kActors, (Behaviour)(i / 640 % kBehaviourCount));
            codegen.Steer(i % kActors, in, out);
            in[0] = 1 + out[0] * 1e-3f;
        }
        break;
    }
    default: return -1;
    }
    double elapsed = NowMs() - start;
    Reset();
    CallGlobal(lua_, "reset", 0, error);
    return elapsed;
}

}  // namespace bench
