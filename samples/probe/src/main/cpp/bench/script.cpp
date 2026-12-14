// Lua 5.1 bindings: the game scripts in assets/bench/scripts drive the director, traffic AI, the
// crowd and the neon signs through the `bench` table, as script-heavy mobile games did.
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

#include "sim.h"

namespace bench {

namespace {

Simulation* Sim(lua_State* L) {
    return static_cast<Simulation*>(lua_touserdata(L, lua_upvalueindex(1)));
}

float Num(lua_State* L, int i) {
    return (float)luaL_checknumber(L, i);
}

int LuaCamera(lua_State* L) {
    Simulation* s = Sim(L);
    s->camera.eye = V3(Num(L, 1), Num(L, 2), Num(L, 3));
    s->camera.target = V3(Num(L, 4), Num(L, 5), Num(L, 6));
    s->camera.fov = Num(L, 7) * (kPi / 180.0f);
    s->camera.roll = (float)luaL_optnumber(L, 8, 0.0);
    return 0;
}

Vec3 PostVector(lua_State* L, const char* field) {
    lua_getfield(L, 1, field);
    luaL_checktype(L, -1, LUA_TTABLE);
    lua_rawgeti(L, -1, 1);
    lua_rawgeti(L, -2, 2);
    lua_rawgeti(L, -3, 3);
    Vec3 value = V3(Num(L, -3), Num(L, -2), Num(L, -1));
    lua_pop(L, 4);
    return value;
}

int LuaPost(lua_State* L) {
    static const char* const kNames[kPostCount] = {
        "exposure", "bloom",     "focus",       "focus_range", "motion_blur",    "letterbox", "fade",
        "flash",    "grain",     "vignette",    "aberration",  "saturation",     "dof",       "title",
        "rain",     "sky_flash", "fog_density", "fog_height",  "bloom_threshold"};
    Simulation* s = Sim(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    s->lighting = {PostVector(L, "fog"),        PostVector(L, "sky"),
                   PostVector(L, "ground"),     Normalize(PostVector(L, "moon_dir")),
                   PostVector(L, "moon_color"), PostVector(L, "lamp_tint"),
                   PostVector(L, "ad_tint")};
    for (int i = 0; i < kPostCount; ++i) {
        lua_getfield(L, 1, kNames[i]);
        if (lua_isnumber(L, -1)) s->post[i] = (float)lua_tonumber(L, -1);
        lua_pop(L, 1);
    }
    return 0;
}

int LuaShot(lua_State* L) {
    Simulation* s = Sim(L);
    s->shot = luaL_checkint(L, 1);
    s->subtitle = luaL_optint(L, 2, 0);
    s->time_scale = (float)luaL_optnumber(L, 3, 1.0);
    return 0;
}

int LuaEvent(lua_State* L) {
    Simulation* s = Sim(L);
    const char* name = luaL_checkstring(L, 1);
    int kind = strcmp(name, "lightning") == 0 ? 0 : (strcmp(name, "explosion") == 0 ? 1 : 2);
    s->events.push_back({kind, V3(Num(L, 2), Num(L, 3), Num(L, 4)), (float)luaL_optnumber(L, 5, 1.0)});
    return 0;
}

int LuaLight(lua_State* L) {
    Simulation* s = Sim(L);
    int i = luaL_checkint(L, 1) - 1;
    if (i >= 0 && i < kLights) s->light_level[i] = Num(L, 2);
    return 0;
}

int LuaLane(lua_State* L) {
    Simulation* s = Sim(L);
    int lane = luaL_checkint(L, 1) - 1;
    if (lane < 0 || lane >= (int)s->world->lanes.size()) return luaL_error(L, "bad lane");
    Vec3 t;
    Vec3 p = s->world->lanes[lane].Eval(Num(L, 2), &t);
    lua_pushnumber(L, p.x), lua_pushnumber(L, p.y), lua_pushnumber(L, p.z);
    lua_pushnumber(L, t.x), lua_pushnumber(L, t.y), lua_pushnumber(L, t.z);
    lua_pushnumber(L, s->world->lanes[lane].total);
    return 7;
}

// car(i) -> lane, sublane, s, speed, lane length, gap to the car ahead, its speed
int LuaCar(lua_State* L) {
    Simulation* s = Sim(L);
    int i = luaL_checkint(L, 1) - 1;
    const Vehicle& v = s->vehicles[(size_t)i];
    const bench::Lane& lane = s->world->lanes[(size_t)v.lane];
    // The simulation sorts each lane every frame and records the vehicle ahead.
    float gap = 1e4f, lead_speed = v.speed;
    if (v.leader >= 0 && v.leader != i) {
        const Vehicle& l = s->vehicles[(size_t)v.leader];
        gap = fmodf(l.s - v.s + lane.total, lane.total) - 6.0f;
        lead_speed = l.speed;
    }
    lua_pushinteger(L, v.lane + 1);
    lua_pushinteger(L, v.sublane);
    lua_pushnumber(L, v.s);
    lua_pushnumber(L, v.speed);
    lua_pushnumber(L, lane.total);
    lua_pushnumber(L, gap);
    lua_pushnumber(L, lead_speed);
    return 7;
}

int LuaDrive(lua_State* L) {
    Simulation* s = Sim(L);
    Vehicle& v = s->vehicles[(size_t)(luaL_checkint(L, 1) - 1)];
    v.accel = Num(L, 2);
    v.sublane = luaL_optint(L, 3, v.sublane);
    return 0;
}

int LuaAgent(lua_State* L) {
    Simulation* s = Sim(L);
    const bench::Agent& a = s->agents[(size_t)(luaL_checkint(L, 1) - 1)];
    lua_pushnumber(L, a.pos.x), lua_pushnumber(L, a.pos.z);
    lua_pushnumber(L, a.target.x), lua_pushnumber(L, a.target.z);
    lua_pushinteger(L, a.state);
    return 5;
}

int LuaWalk(lua_State* L) {
    Simulation* s = Sim(L);
    bench::Agent& a = s->agents[(size_t)(luaL_checkint(L, 1) - 1)];
    a.target = V3(Num(L, 2), 0.3f, Num(L, 3));
    a.speed_target = Num(L, 4);
    a.state = luaL_optint(L, 5, a.state);
    return 0;
}

int LuaDropship(lua_State* L) {
    Simulation* s = Sim(L);
    s->dropship_pos = V3(Num(L, 1), Num(L, 2), Num(L, 3));
    s->dropship_aim = V3(Num(L, 4), Num(L, 5), Num(L, 6));
    return 0;
}

int LuaHero(lua_State* L) {
    Simulation* s = Sim(L);
    s->hero_gesture = Num(L, 1);
    return 0;
}

// track(name) -> position and forward of a scene entity for camera rigs.
int LuaTrack(lua_State* L) {
    Simulation* s = Sim(L);
    const char* name = luaL_checkstring(L, 1);
    Vec3 p = {}, f = {0, 0, 1};
    if (strcmp(name, "herocar") == 0) {
        const Vehicle& v = s->vehicles[(size_t)s->hero_car];
        p = v.pos, f = v.forward;
    } else if (strcmp(name, "hero") == 0) {
        p = s->hero_pos, f = s->hero_facing;
    } else if (strcmp(name, "dropship") == 0) {
        p = s->dropship_pos, f = s->dropship_forward;
    } else if (strcmp(name, "spire") == 0) {
        p = s->world->spire_pos;
    }
    lua_pushnumber(L, p.x), lua_pushnumber(L, p.y), lua_pushnumber(L, p.z);
    lua_pushnumber(L, f.x), lua_pushnumber(L, f.y), lua_pushnumber(L, f.z);
    return 6;
}

int LuaCounts(lua_State* L) {
    Simulation* s = Sim(L);
    lua_pushinteger(L, (lua_Integer)s->vehicles.size());
    lua_pushinteger(L, (lua_Integer)s->agents.size());
    lua_pushinteger(L, kLights);
    lua_pushinteger(L, (lua_Integer)s->world->lanes.size());
    lua_pushinteger(L, s->hero_car + 1);
    return 5;
}

}  // namespace

lua_State* CreateLua(Simulation* sim) {
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    static const luaL_Reg kFunctions[] = {
        {"camera", LuaCamera},     {"post", LuaPost}, {"shot", LuaShot},   {"event", LuaEvent},   {"light", LuaLight},
        {"lane", LuaLane},         {"car", LuaCar},   {"drive", LuaDrive}, {"agent", LuaAgent},   {"walk", LuaWalk},
        {"dropship", LuaDropship}, {"hero", LuaHero}, {"track", LuaTrack}, {"counts", LuaCounts}, {nullptr, nullptr}};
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

void CloseLua(lua_State* L) {
    lua_close(L);
}

}  // namespace bench
