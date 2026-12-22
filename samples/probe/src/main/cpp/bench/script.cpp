// Lua 5.1 bindings: the game scripts in assets/bench/scripts drive the director, traffic, pedestrian
// goals and the battle through the `bench` table, as script-heavy mobile games did. Indices are 1-based.
#include <locale.h>
#include <string.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>

// The Lua lexer's localeconv (see CMakeLists.txt): the C locale's decimal point.
struct lconv* ogbench_localeconv() {
    static char point[] = ".";
    static struct lconv conv;
    conv.decimal_point = point;
    return &conv;
}
}

#include "audio.h"
#include "sim.h"

namespace bench {

namespace {

Simulation* Sim(lua_State* L) {
    return static_cast<Simulation*>(lua_touserdata(L, lua_upvalueindex(1)));
}

float Num(lua_State* L, int i) {
    return (float)luaL_checknumber(L, i);
}

Vec3 Vector(lua_State* L, int i) {
    return V3(Num(L, i), Num(L, i + 1), Num(L, i + 2));
}

int Index(lua_State* L, int i, int count) {
    int value = luaL_checkint(L, i) - 1;
    luaL_argcheck(L, value >= 0 && value < count, i, "index out of range");
    return value;
}

void Push(lua_State* L, Vec3 v) {
    lua_pushnumber(L, v.x), lua_pushnumber(L, v.y), lua_pushnumber(L, v.z);
}

float Field(lua_State* L, const char* name, float fallback) {
    lua_getfield(L, 1, name);
    float value = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : fallback;
    lua_pop(L, 1);
    return value;
}

Vec3 VectorField(lua_State* L, const char* name) {
    lua_getfield(L, 1, name);
    luaL_checktype(L, -1, LUA_TTABLE);
    Vec3 out;
    float* at = &out.x;
    for (int k = 0; k < 3; ++k) {
        lua_rawgeti(L, -1, k + 1);
        at[k] = (float)luaL_checknumber(L, -1);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return out;
}

// camera(eye, target, vertical fov in degrees, roll, near, far)
int LuaCamera(lua_State* L) {
    CameraState& c = Sim(L)->camera;
    c.eye = Vector(L, 1), c.target = Vector(L, 4);
    c.fov = Num(L, 7) * (kPi / 180);
    c.roll = (float)luaL_optnumber(L, 8, 0);
    c.near_z = (float)luaL_optnumber(L, 9, 2);
    c.far_z = (float)luaL_optnumber(L, 10, 90000);
    return 0;
}

int LuaLook(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    Look& l = Sim(L)->look;
    l.sun = Normalize(VectorField(L, "sun"));
    l.sun_color = VectorField(L, "sun_color"), l.warm = VectorField(L, "warm"), l.cool = VectorField(L, "cool");
    l.zenith = VectorField(L, "zenith");
    l.cloud_lit = VectorField(L, "cloud_lit"), l.cloud_shade = VectorField(L, "cloud_shade");
    l.sun_power = Field(L, "sun_power", 12), l.ambient = Field(L, "ambient", 0.6f);
    l.density = Field(L, "density", 5e-5f), l.height_fog = Field(L, "height_fog", 2.6f);
    l.height_scale = Field(L, "height_scale", 110), l.glow = Field(L, "glow", 1);
    return 0;
}

int LuaPost(lua_State* L) {
    static const char* const kNames[kPostCount] = {"exposure",    "bloom",      "bloom_threshold", "shafts",
                                                   "motion_blur", "saturation", "contrast",        "vignette",
                                                   "grain",       "fade",       "flash",           "title"};
    luaL_checktype(L, 1, LUA_TTABLE);
    Simulation* s = Sim(L);
    for (int i = 0; i < kPostCount; ++i)
        s->post[i] = Field(L, kNames[i], s->post[i]);
    return 0;
}

// shot(index, subtitle, set, cloud level)
int LuaShot(lua_State* L) {
    Simulation* s = Sim(L);
    s->shot = luaL_checkint(L, 1);
    s->subtitle = luaL_checkint(L, 2);
    s->set = (uint32_t)luaL_checkint(L, 3);
    s->cloud_level = Num(L, 4);
    return 0;
}

// shadow(centre, radius, focus, focus radius): the per-shot map and the per-frame map of moving things
int LuaShadow(lua_State* L) {
    Simulation* s = Sim(L);
    s->shadow_center = Vector(L, 1), s->shadow_radius = Num(L, 4);
    s->focus = Vector(L, 5), s->focus_radius = Num(L, 8);
    return 0;
}

int LuaShip(lua_State* L) {
    Simulation* s = Sim(L);
    s->ship_pos = Vector(L, 1);
    s->ship_yaw = Num(L, 4), s->ship_pitch = Num(L, 5), s->ship_scale = Num(L, 6);
    return 0;
}

int LuaBeam(lua_State* L) {
    Simulation* s = Sim(L);
    s->beam = {Vector(L, 1), Vector(L, 4), Num(L, 7), Num(L, 8)};
    return 0;
}

int LuaShield(lua_State* L) {
    Simulation* s = Sim(L);
    for (int i = 0; i < 4; ++i)
        s->shield[i] = Num(L, i + 1);
    s->shield_level = Num(L, 5);
    s->shield_hit = Vector(L, 6);
    return 0;
}

int LuaEvent(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    int kind = strcmp(name, "explosion") == 0 ? 0 : (strcmp(name, "sparks") == 0 ? 1 : 2);
    Sim(L)->events.push_back({kind, Vector(L, 2), (float)luaL_optnumber(L, 5, 1)});
    return 0;
}

int LuaSound(lua_State* L) {
    static const char* const kNames[kSoundCount] = {"explosion", "pass", "sparks", "missile",
                                                    "charge",    "horn", "laser"};
    const char* name = luaL_checkstring(L, 1);
    for (int i = 0; i < kSoundCount; ++i)
        if (strcmp(name, kNames[i]) == 0)
            Sim(L)->events.push_back(
                {3, V3((float)i, (float)luaL_optnumber(L, 3, 1), (float)luaL_optnumber(L, 4, 0)), Num(L, 2)});
    return 0;
}

int LuaBlast(lua_State* L) {
    Sim(L)->physics.Blast(Vector(L, 1), Num(L, 4), Num(L, 5));
    return 0;
}

int LuaWind(lua_State* L) {
    Sim(L)->physics.Wind(Vector(L, 1));
    return 0;
}

int LuaCrate(lua_State* L) {
    Sim(L)->physics.DropCrate(Index(L, 1, kCrates), Vector(L, 2));
    return 0;
}

// lane(i, s) -> position, tangent, length
int LuaLane(lua_State* L) {
    Simulation* s = Sim(L);
    const Lane& lane = s->world->lanes[(size_t)Index(L, 1, (int)s->world->lanes.size())];
    Vec3 tangent, p = lane.Eval(Num(L, 2), &tangent);
    Push(L, p), Push(L, tangent);
    lua_pushnumber(L, lane.total);
    return 7;
}

// car(i) -> lane, sublane, s, speed, lane length, gap to the car ahead, its speed, position, forward
int LuaCar(lua_State* L) {
    Simulation* s = Sim(L);
    int i = Index(L, 1, kCars);
    const Vehicle& v = s->vehicles[(size_t)i];
    const Lane& lane = s->world->lanes[(size_t)v.lane];
    float gap = 1e4f, lead_speed = v.speed;
    if (v.leader >= 0 && v.leader != i) {
        const Vehicle& l = s->vehicles[(size_t)v.leader];
        gap = fmodf(l.s - v.s + lane.total, lane.total) - 20;
        lead_speed = l.speed;
    }
    lua_pushinteger(L, v.lane + 1), lua_pushinteger(L, v.sublane);
    lua_pushnumber(L, v.s), lua_pushnumber(L, v.speed), lua_pushnumber(L, lane.total);
    lua_pushnumber(L, gap), lua_pushnumber(L, lead_speed);
    Push(L, v.pos), Push(L, v.forward);
    return 13;
}

int LuaDrive(lua_State* L) {
    Vehicle& v = Sim(L)->vehicles[(size_t)Index(L, 1, kCars)];
    v.accel = Num(L, 2);
    v.sublane = luaL_optint(L, 3, v.sublane);
    return 0;
}

int LuaCitizen(lua_State* L) {
    const Citizen& c = Sim(L)->citizens[(size_t)Index(L, 1, kCitizens)];
    lua_pushnumber(L, c.pos.x), lua_pushnumber(L, c.pos.z), lua_pushnumber(L, c.speed);
    return 3;
}

int LuaWalk(lua_State* L) {
    Simulation* s = Sim(L);
    int i = Index(L, 1, kCitizens);
    s->citizens[(size_t)i].face = -1e9f;
    s->citizens[(size_t)i].gesture = 0;
    if (i < kPlazaCrowd)
        s->plaza.Walk(i, Num(L, 2), Num(L, 3), Num(L, 4));
    else
        s->terrace.Walk(i - kPlazaCrowd, Num(L, 2), Num(L, 3), Num(L, 4));
    return 0;
}

// watch(i, x, z, gesture): stop, turn to a point and look up (1) or point (2)
int LuaWatch(lua_State* L) {
    Simulation* s = Sim(L);
    int i = Index(L, 1, kCitizens);
    Citizen& c = s->citizens[(size_t)i];
    c.face = atan2f(Num(L, 2) - c.pos.x, Num(L, 3) - c.pos.z);
    c.gesture = luaL_checkint(L, 4);
    if (i < kPlazaCrowd)
        s->plaza.Walk(i, 0, 0, 0);
    else
        s->terrace.Walk(i - kPlazaCrowd, 0, 0, 0);
    return 0;
}

// fighter(i) -> position, velocity, health, target
int LuaFighter(lua_State* L) {
    const Fighter& f = Sim(L)->fighters[(size_t)Index(L, 1, kFighters)];
    Push(L, f.pos), Push(L, f.vel);
    lua_pushnumber(L, f.health);
    lua_pushinteger(L, f.target + 1);
    return 8;
}

int BehaviourName(lua_State* L, int i) {
    static const char* const kNames[] = {"seek", "pursue", "orbit", "weave", "evade", "brake", nullptr};
    return luaL_checkoption(L, i, nullptr, kNames);
}

// steer(i, behaviour, speed, gain, phase, target): behaviour changes patch the pilot's code stub
int LuaSteer(lua_State* L) {
    Simulation* s = Sim(L);
    int i = Index(L, 1, kFighters);
    Fighter& f = s->fighters[(size_t)i];
    s->codegen.SetBehaviour(i, (Behaviour)BehaviourName(L, 2));
    f.speed = Num(L, 3);
    s->codegen.SetGain(i, Num(L, 4));
    f.phase = Num(L, 5);
    f.target = luaL_optint(L, 6, 0) - 1;
    if (f.target >= kFighters) f.target = -1;
    f.lead = 0.35f;
    return 0;
}

// aim(i, goal, axis)
int LuaAim(lua_State* L) {
    Fighter& f = Sim(L)->fighters[(size_t)Index(L, 1, kFighters)];
    f.goal = Vector(L, 2);
    if (lua_gettop(L) >= 7) f.axis = Normalize(Vector(L, 5));
    return 0;
}

int LuaFire(lua_State* L) {
    Sim(L)->Fire(Index(L, 1, kFighters));
    return 0;
}

int LuaLaunch(lua_State* L) {
    lua_pushboolean(L, Sim(L)->Launch(Index(L, 1, kFighters), Index(L, 2, kFighters)));
    return 1;
}

int LuaSpawn(lua_State* L) {
    Sim(L)->Spawn(Index(L, 1, kFighters), Vector(L, 2), Vector(L, 5));
    return 0;
}

// swarm(i, behaviour, goal, speed, gain, phase)
int LuaSwarm(lua_State* L) {
    Simulation* s = Sim(L);
    int i = Index(L, 1, kDrones);
    s->codegen.SetBehaviour(kFighters + i, (Behaviour)BehaviourName(L, 2));
    Swarm& w = s->swarm[(size_t)i];
    w.goal = Vector(L, 3);
    w.speed = Num(L, 6);
    s->codegen.SetGain(kFighters + i, Num(L, 7));
    w.phase = Num(L, 8);
    Vec3 out = s->physics.drones[(size_t)i].pos - w.goal;
    w.axis = Normalize(V3(-out.z, 0.05f, out.x));
    return 0;
}

int LuaDrone(lua_State* L) {
    const Body& b = Sim(L)->physics.drones[(size_t)Index(L, 1, kDrones)];
    Push(L, b.pos), Push(L, b.vel);
    return 6;
}

// mech(i, position, yaw, pitch, clip, clip time, thrust)
int LuaMech(lua_State* L) {
    static const char* const kNames[] = {"kneel", "launch", "fly", nullptr};
    Mech& m = Sim(L)->mechs[Index(L, 1, kMechs)];
    m.pos = Vector(L, 2);
    m.yaw = Num(L, 5), m.pitch = Num(L, 6);
    m.clip = luaL_checkoption(L, 7, nullptr, kNames);
    m.clip_time = Num(L, 8), m.thrust = Num(L, 9);
    return 0;
}

int LuaCounts(lua_State* L) {
    lua_pushinteger(L, kCars), lua_pushinteger(L, kPlazaCrowd), lua_pushinteger(L, kTerraceCrowd);
    lua_pushinteger(L, kFighters), lua_pushinteger(L, kDrones), lua_pushinteger(L, kMechs), lua_pushinteger(L, kCrates);
    return 7;
}

}  // namespace

lua_State* CreateLua(Simulation* sim) {
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    static const luaL_Reg kFunctions[] = {
        {"camera", LuaCamera},   {"look", LuaLook},   {"post", LuaPost},   {"shot", LuaShot},
        {"shadow", LuaShadow},   {"ship", LuaShip},   {"beam", LuaBeam},   {"shield", LuaShield},
        {"event", LuaEvent},     {"sound", LuaSound}, {"blast", LuaBlast}, {"wind", LuaWind},
        {"crate", LuaCrate},     {"lane", LuaLane},   {"car", LuaCar},     {"drive", LuaDrive},
        {"citizen", LuaCitizen}, {"walk", LuaWalk},   {"watch", LuaWatch}, {"fighter", LuaFighter},
        {"steer", LuaSteer},     {"aim", LuaAim},     {"fire", LuaFire},   {"launch", LuaLaunch},
        {"spawn", LuaSpawn},     {"swarm", LuaSwarm}, {"drone", LuaDrone}, {"mech", LuaMech},
        {"counts", LuaCounts},   {nullptr, nullptr}};
    lua_newtable(L);
    for (const luaL_Reg* r = kFunctions; r->name; ++r) {
        lua_pushlightuserdata(L, sim);
        lua_pushcclosure(L, r->func, 1);
        lua_setfield(L, -2, r->name);
    }
    lua_setglobal(L, "bench");
    return L;
}

bool RunChunk(lua_State* L, const std::vector<uint8_t>& code, const std::string& name, std::string& error) {
    std::string chunk = "@" + name;
    if (luaL_loadbuffer(L, reinterpret_cast<const char*>(code.data()), code.size(), chunk.c_str()) ||
        lua_pcall(L, 0, 0, 0)) {
        error = lua_tostring(L, -1);
        lua_pop(L, 1);
        return false;
    }
    return true;
}

bool CallGlobal(lua_State* L, const char* function, int argument, std::string& error) {
    lua_getglobal(L, function);
    lua_pushinteger(L, argument);
    if (lua_pcall(L, 1, 0, 0)) {
        error = lua_tostring(L, -1);
        lua_pop(L, 1);
        return false;
    }
    return true;
}

int LuaKilobytes(lua_State* L) {
    return lua_gc(L, LUA_GCCOUNT, 0);
}

}  // namespace bench
