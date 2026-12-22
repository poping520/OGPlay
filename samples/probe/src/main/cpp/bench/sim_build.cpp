// Render-packet assembly: camera, culling and levels of detail, the sorted sprite batch, additive
// glows and HUD data.
#include <algorithm>

#include "sim.h"

namespace bench {

namespace {

constexpr int kHumanBones = 21;
constexpr float kHdrRange = 6.0f;

int8_t Q(float v) {
    return (int8_t)(int)(Clamp(v, -1.0f, 1.0f) * 127.0f + (v < 0 ? -0.5f : 0.5f));
}

uint8_t Unorm(float v) {
    return (uint8_t)(Saturate(v) * 255.0f + 0.5f);
}

uint8_t Hdr(float v) {  // Matches the shaders' encoding of HDR colours in 8 bits.
    return (uint8_t)(sqrtf(Saturate(v * (1.0f / kHdrRange))) * 255.0f + 0.5f);
}

// Atlas cells of tools/bench_assets/clouds.py: six clouds, two smoke puffs, two fireballs.
struct AtlasCell {
    float u, v, w, h;
};

const AtlasCell kCells[10] = {{0, 0, 0.5f, 0.25f},         {0.5f, 0, 0.5f, 0.25f},       {0, 0.25f, 0.5f, 0.25f},
                              {0.5f, 0.25f, 0.5f, 0.25f},  {0, 0.5f, 0.5f, 0.25f},       {0.5f, 0.5f, 0.5f, 0.25f},
                              {0, 0.75f, 0.25f, 0.25f},    {0.25f, 0.75f, 0.25f, 0.25f}, {0.5f, 0.75f, 0.25f, 0.25f},
                              {0.75f, 0.75f, 0.25f, 0.25f}};

// Opaque order: program, material and mesh first, then near to far.
bool DrawOrder(const DrawItem& a, const DrawItem& b) {
    if (a.kind != b.kind) return a.kind < b.kind;
    if (a.material != b.material) return a.material < b.material;
    if (a.mesh != b.mesh) return a.mesh < b.mesh;
    if (a.submesh != b.submesh) return a.submesh < b.submesh;
    return a.depth < b.depth;
}

void Quad(std::vector<GlowVertex>& out, Vec3 a, Vec3 b, Vec3 side_a, Vec3 side_b, float profile, Vec3 color) {
    // u + 2 * profile selects the falloff in the shader: 0 disc, 1 streak, 2 beam.
    uint8_t r = Hdr(color.x), g = Hdr(color.y), bl = Hdr(color.z);
    float u = profile * 2;
    out.push_back({a.x - side_a.x, a.y - side_a.y, a.z - side_a.z, u, 0, r, g, bl, 255});
    out.push_back({a.x + side_a.x, a.y + side_a.y, a.z + side_a.z, u, 1, r, g, bl, 255});
    out.push_back({b.x + side_b.x, b.y + side_b.y, b.z + side_b.z, u + 1, 1, r, g, bl, 255});
    out.push_back({b.x - side_b.x, b.y - side_b.y, b.z - side_b.z, u + 1, 0, r, g, bl, 255});
}

}  // namespace

float Simulation::FogAmount(Vec3 pos) const {
    float height = 1 + look.height_fog * expf(-fmaxf(pos.y, -200) / look.height_scale);
    height *= 0.25f + 0.75f * expf(-fmaxf(pos.y, 0) * (1.0f / 2600));
    return 1 - expf(-Length(pos - camera.eye) * look.density * height);
}

void Simulation::BuildCamera(Packet& out, float aspect) {
    CameraState& cam = camera;
    Vec3 eye = cam.eye, target = cam.target;
    // Handheld drift plus blast shake.
    float t = sim_time_, reach = Length(target - eye), amount = 0.0009f + 0.012f * shake_;
    float rate = 1 + 7 * Saturate(shake_ * 3);
    target += V3(sinf(t * 1.3f * rate) + 0.5f * sinf(t * 2.9f * rate),
                 sinf(t * 1.7f * rate + 1) + 0.5f * sinf(t * 3.7f * rate), sinf(t * 1.1f * rate + 2)) *
              (reach * amount);
    Vec3 forward = Normalize(target - eye);
    Vec3 up = QRotate(QAxis(forward, cam.roll), V3(0, 1, 0));
    cam.view = LookAt(eye, target, up);
    cam.proj = Perspective(cam.fov, aspect, cam.near_z, cam.far_z);
    cam.viewproj = Mul(cam.proj, cam.view);
    out.cam = cam;
    bool cut = shot != prev_shot_;
    out.prev_viewproj = cut ? cam.viewproj : prev_viewproj_;
    out.static_shadow_dirty = cut;
    prev_viewproj_ = cam.viewproj;
    prev_shot_ = shot;
    frustum_ = FrustumFrom(cam.viewproj);

    auto light = [&](Vec3 center, float radius, float depth, int size) {
        Vec3 up_hint = fabsf(look.sun.y) > 0.95f ? V3(0, 0, 1) : V3(0, 1, 0);
        Mat4 view = LookAt(center + look.sun * depth, center, up_hint);
        // Snap to texels so the dynamic map does not shimmer.
        float texel = 2 * radius / size;
        view.m[12] = roundf(view.m[12] / texel) * texel;
        view.m[13] = roundf(view.m[13] / texel) * texel;
        Mat4 ortho = Identity();
        ortho.m[0] = ortho.m[5] = 1 / radius;
        ortho.m[10] = -1 / depth;
        ortho.m[14] = -1;
        return Mul(ortho, view);
    };
    out.static_shadow = light(shadow_center, shadow_radius, 5000, kStaticShadow);
    out.dynamic_shadow = light(focus, focus_radius, focus_radius * 4 + 60, kDynamicShadow);
    out.dynamic_shadow_radius = focus_radius;
}

void Simulation::AddMesh(Packet& out, const Mesh* mesh, const Mat4& model, float depth, Vec3 tint, float seed,
                         float fog, bool shadow) {
    DrawItem item = {};
    item.kind = kItemMesh;
    item.mesh = mesh;
    item.bones = -1;
    item.depth = depth;
    item.model = model;
    item.tint[0] = tint.x, item.tint[1] = tint.y, item.tint[2] = tint.z, item.tint[3] = 1;
    item.params[0] = seed, item.params[1] = fog;
    for (size_t s = 0; s < mesh->submeshes.size(); ++s) {
        item.submesh = (uint16_t)s;
        item.material = (uint8_t)MaterialFromName(mesh->submeshes[s].material);
        out.opaque.push_back(item);
        if (shadow) out.dynamic_casters.push_back(item);
    }
}

void Simulation::BuildStatics(Packet& out) {
    const Vec3 white = V3(1, 1, 1);
    for (const Instance& instance : world->landmarks) {
        if (!(instance.sets & set)) continue;
        if (out.static_shadow_dirty) {
            Vec3 d = instance.center - shadow_center;
            d = d - look.sun * Dot(d, look.sun);
            if (Length(d) < shadow_radius * 1.45f + instance.radius) {
                DrawItem item = {};
                item.kind = kItemMesh;
                item.mesh = shadow_radius < 900 ? instance.near_mesh : instance.far_mesh;
                item.model = instance.model;
                for (size_t s = 0; s < item.mesh->submeshes.size(); ++s)
                    item.submesh = (uint16_t)s, out.static_casters.push_back(item);
            }
        }
        if (!BoxVisible(frustum_, instance.lo, instance.hi)) continue;
        // Distance to the box, since the elevator is 15 km tall.
        Vec3 e = camera.eye;
        Vec3 nearest = V3(Clamp(e.x, instance.lo.x, instance.hi.x), Clamp(e.y, instance.lo.y, instance.hi.y),
                          Clamp(e.z, instance.lo.z, instance.hi.z));
        float distance = Length(nearest - e);
        if (instance.radius < 5 && distance > 700) continue;
        AddMesh(out, distance < 1900 ? instance.near_mesh : instance.far_mesh, instance.model, distance, white,
                instance.seed, 1, false);
    }
    for (const Cell& cell : world->cells) {
        if (!(cell.sets & set)) continue;
        if (out.static_shadow_dirty) {
            for (int index : cell.instances) {
                const Instance& instance = world->fillers[(size_t)index];
                Vec3 d = instance.center - shadow_center;
                d = d - look.sun * Dot(d, look.sun);
                if (Length(d) > shadow_radius * 1.45f + instance.radius) continue;
                DrawItem item = {};
                item.kind = kItemMesh;
                item.mesh = instance.far_mesh;
                item.model = instance.model;
                for (size_t s = 0; s < item.mesh->submeshes.size(); ++s)
                    item.submesh = (uint16_t)s, out.static_casters.push_back(item);
            }
        }
        if (!BoxVisible(frustum_, cell.lo, cell.hi)) continue;
        Vec3 e = camera.eye;
        Vec3 nearest =
            V3(Clamp(e.x, cell.lo.x, cell.hi.x), Clamp(e.y, cell.lo.y, cell.hi.y), Clamp(e.z, cell.lo.z, cell.hi.z));
        float distance = Length(nearest - e);
        if (distance > 1400) {
            for (int index : cell.batches) {
                DrawItem item = {};
                item.kind = kItemBatch;
                item.material = (uint8_t)world->batches[(size_t)index].material;
                item.batch = index;
                item.bones = -1;
                item.depth = distance;
                item.model = Identity();
                for (float& c : item.tint)
                    c = 1;
                item.params[1] = 1;
                out.opaque.push_back(item);
            }
            continue;
        }
        for (int index : cell.instances) {
            const Instance& instance = world->fillers[(size_t)index];
            if (!BoxVisible(frustum_, instance.lo, instance.hi)) continue;
            float d = Length(V3(instance.center.x - e.x, 0, instance.center.z - e.z));
            AddMesh(out, d < 900 ? instance.near_mesh : instance.far_mesh, instance.model, d, white, instance.seed, 1,
                    false);
        }
    }
    if (ship_scale > 0) {
        Quat turn = QMul(QAxis(V3(0, 1, 0), ship_yaw), QAxis(V3(1, 0, 0), ship_pitch));
        Mat4 model = Compose(ship_pos, turn, V3(ship_scale, ship_scale, ship_scale));
        float distance = Length(ship_pos - camera.eye);
        if (SphereVisible(frustum_, ship_pos, ship_[0]->radius * ship_scale))
            AddMesh(out, ship_[distance < 11000 ? 0 : 1], model, distance, V3(1, 1, 1), 0, 0.42f, false);
    }
}

void Simulation::BuildActors(Packet& out, const float* drones, int drone_count) {
    const Vec3 white = V3(1, 1, 1);
    Vec3 eye = camera.eye;
    auto near_focus = [&](Vec3 p, float r) { return Length(p - focus) < focus_radius * 1.3f + r; };
    auto add = [&](const Mesh* const* levels, const Mat4& model, Vec3 pos, float radius, float far, Vec3 tint,
                   float seed) {
        float distance = Length(pos - eye);
        bool shadow = near_focus(pos, radius);
        if (distance > far || (!shadow && !SphereVisible(frustum_, pos, radius))) return;
        AddMesh(out, levels[distance > radius * 14 ? 1 : 0], model, distance, tint, seed, 1, shadow);
    };
    for (size_t i = 0; i < vehicles.size(); ++i) {
        const Vehicle& v = vehicles[i];
        if (!(world->lanes[(size_t)v.lane].sets & set)) continue;
        Vec3 up = QRotate(QAxis(v.forward, v.bank), V3(0, 1, 0));
        add(car_meshes_[v.model], Frame(v.pos, -v.forward, up), v.pos, 10, 1100, v.tint, (i & 15) / 15.0f);
    }
    for (int i = 0; i < kFighters; ++i) {
        const Fighter& f = fighters[(size_t)i];
        const Mesh* const* levels = i & 1 ? raider_ : interceptor_;
        add(levels, Frame(f.pos, -Normalize(f.vel), f.up), f.pos, 16, 6000, white, i / 20.0f);
    }
    for (const Missile& m : missiles) {
        if (m.life <= 0) continue;
        const Mesh* levels[2] = {missile_, missile_};
        add(levels, Frame(m.pos, -Normalize(m.vel), V3(0, 1, 0), 1.4f), m.pos, 5, 1500, white, 0);
    }
    if (set == kSetCity) {
        const Mesh* levels[2] = {drone_, drone_};
        for (const Body& b : physics.drones)
            add(levels, b.model, b.pos, 6, 1500, white, 0);
        for (int i = 0; i < drone_count; ++i) {
            const float* d = drones + i * 6;
            Vec3 pos = V3(d[0], d[1], d[2]), vel = V3(d[3], d[4], d[5]);
            add(levels, Frame(pos, -Normalize(V3(vel.x, vel.y * 0.3f, vel.z)), V3(0, 1, 0), 1.6f), pos, 9, 2600, white,
                0);
        }
        const Mesh* crates[2] = {crate_, crate_};
        for (const Body& b : physics.crates)
            add(crates, b.model, b.pos, 7, 1600, white, 0);
        // Liners on slow approach patterns around the elevator.
        for (int i = 0; i < 5; ++i) {
            static const float kPhase[5] = {4.15f, 3.6f, 5.3f, 1.2f, 2.4f};
            float a = kPhase[i] + sim_time_ * (0.012f + 0.003f * i), r = 2100.0f + 330 * i;
            Vec3 pos = V3(180 + cosf(a) * r, 860 + 95.0f * i, 300 - sinf(a) * r);
            Vec3 forward = V3(-sinf(a), 0.02f, -cosf(a));
            add(liner_, Frame(pos, -forward, V3(0, 1, 0)), pos, 140, 9000, white, i / 5.0f);
        }
    }
    if (set == kSetBridge) {
        for (int i = 0; i < kBridgeSections; ++i) {
            const Mesh* levels[2] = {sections_[i], sections_[i]};
            const Body& b = physics.sections[(size_t)i];
            add(levels, b.model, b.pos, 100, 9000, white, 0.4f);
        }
        for (const Body& b : physics.fragments) {
            const Mesh* levels[2] = {debris_[b.mesh], debris_[b.mesh]};
            if (b.active && b.pos.y > -300) add(levels, b.model, b.pos, 45, 4000, white, 0.6f);
        }
    }

    // Citizens: palettes were computed for everyone; only those in view are drawn.
    out.bones = palettes_;
    int first = set == kSetDescent ? kPlazaCrowd : 0, last = set == kSetDescent ? kCitizens : kPlazaCrowd;
    for (int i = first; i < last && set != kSetBridge; ++i) {
        const Citizen& c = citizens[(size_t)i];
        Vec3 center = c.pos + V3(0, 0.9f, 0);
        float distance = Length(center - eye);
        bool shadow = near_focus(center, 1);
        if (distance > kCitizenDrawDistance || (!shadow && !SphereVisible(frustum_, center, 1.2f))) continue;
        DrawItem item = {};
        item.kind = kItemSkinned;
        item.material = kMatPalette;
        item.mesh = citizen_meshes_[i % 3][distance > 26 ? 1 : 0];
        item.bones = i * kHumanBones * 12;
        item.depth = distance;
        item.model = citizen_models_[(size_t)i];
        item.tint[0] = c.tint.x, item.tint[1] = c.tint.y, item.tint[2] = c.tint.z, item.tint[3] = 1;
        item.params[1] = 1;
        out.opaque.push_back(item);
        if (shadow) out.dynamic_casters.push_back(item);
    }

    out.mech_count = kMechs;
    for (int i = 0; i < kMechs; ++i) {
        const Mech& m = mechs[i];
        if (!m.skinned) continue;
        Vec3 center = m.pos + V3(0, 17, 0);
        bool shadow = near_focus(center, 20);
        if (!shadow && !SphereVisible(frustum_, center, 24)) continue;
        DrawItem item = {};
        item.kind = kItemMech;
        item.material = kMatPalette;
        item.mesh = mech_;
        item.batch = i;
        item.bones = -1;
        item.depth = Length(center - eye);
        item.model = Compose(m.pos, QMul(QAxis(V3(0, 1, 0), m.yaw), QAxis(V3(1, 0, 0), m.pitch)), V3(1, 1, 1));
        for (float& t : item.tint)
            t = 1;
        item.params[1] = 1;
        out.opaque.push_back(item);
        if (shadow) out.dynamic_casters.push_back(item);
    }

    out.banner_vertices.clear();
    for (size_t n = 0; n < physics.banner_nodes.size(); ++n) {
        Vec3 p = physics.banner_nodes[n], normal = physics.banner_normals[n];
        int column = (int)n % kBannerW;
        constexpr int swatch = 15;  // "accent" in common.py PALETTE.
        Vertex v = {};
        v.px = p.x, v.py = p.y, v.pz = p.z;
        v.nx = Q(normal.x), v.ny = Q(normal.y), v.nz = Q(normal.z);
        v.u = (swatch % 16 + 0.5f) / 16, v.v = (swatch / 16 + 0.5f) / 16;
        v.ao = (uint8_t)(200 + column * 10), v.a = 255;
        out.banner_vertices.push_back(v);
    }
    if (set == kSetCity && SphereVisible(frustum_, kPlazaCenter + V3(-110, 15, 200), 60)) {
        DrawItem item = {};
        item.kind = kItemBanners;
        item.material = kMatPalette;
        item.bones = -1;
        item.depth = 50;
        item.model = Identity();
        for (float& t : item.tint)
            t = 1;
        item.params[1] = 1;
        out.opaque.push_back(item);
        if (near_focus(kPlazaCenter + V3(-110, 15, 200), 60)) out.dynamic_casters.push_back(item);
    }
}

void Simulation::AddSprite(Vec3 pos, float size, int cell, float angle, Vec3 lit, Vec3 shade, float alpha, float fog) {
    if ((int)billboards_.size() >= kMaxSprites || !SphereVisible(frustum_, pos, size * 0.6f)) return;
    const float* m = camera.view.m;
    float depth = -(m[2] * pos.x + m[6] * pos.y + m[10] * pos.z + m[14]);
    // Sprites fade out before the camera flies through them.
    alpha *= Saturate((depth - camera.near_z * 2) / (size * 0.35f));
    if (alpha < 0.01f) return;
    billboards_.push_back({pos, depth, size, angle, alpha, FogAmount(pos) * fog, lit, shade, cell});
}

void Simulation::BuildSprites(Packet& out) {
    billboards_.clear();
    // The cloud deck: world-anchored grids whose cells double in size with distance.
    const Vec3 eye = camera.eye;
    const float drift = sim_time_ * 6;
    for (int level = 0; level < 7; ++level) {
        float cell = 160.0f * (float)(1 << level), inner = level ? cell * 4 : 0, outer = cell * 8;
        int cx = (int)floorf((eye.x - drift) / cell), cz = (int)floorf(eye.z / cell);
        for (int x = cx - 9; x <= cx + 9; ++x)
            for (int z = cz - 9; z <= cz + 9; ++z) {
                uint32_t h = Hash((uint32_t)(x * 73856093) ^ (uint32_t)(z * 19349663) ^ (uint32_t)level * 83492791u);
                float jx = (h & 255) / 255.0f, jz = (h >> 8 & 255) / 255.0f, js = (h >> 16 & 255) / 255.0f;
                Vec3 pos = V3((x + jx) * cell + drift, 0, (z + jz) * cell);
                float distance = sqrtf((pos.x - eye.x) * (pos.x - eye.x) + (pos.z - eye.z) * (pos.z - eye.z));
                if (distance < inner * 0.88f || distance > outer * 1.12f) continue;
                float fade = Saturate((outer * 1.12f - distance) / (outer * 0.24f));
                if (level) fade = fminf(fade, Saturate((distance - inner * 0.88f) / (inner * 0.24f)));
                float size = cell * 1.65f * (0.7f + 0.65f * js);
                pos.y = cloud_level - size * 0.10f + (jx - 0.45f) * 0.13f * size;
                AddSprite(pos, size, (int)(h >> 24) % 6, 0, look.cloud_lit, look.cloud_shade, fade, 1);
            }
    }
    for (const FixedCloud& c : fixed_clouds_)
        if (c.set & set)
            AddSprite(c.pos + V3(drift, 0, 0), c.size, c.cell, 0, look.cloud_lit, look.cloud_shade, c.alpha, 1);
    for (size_t i = 0; i < particles_.size(); ++i) {
        const SpriteParticle& p = particles_[i];
        const SpriteStyle& s = styles_[i];
        float t = p.age / p.life, fade = Saturate(t * 12) * Saturate((1 - t) * 2.2f);
        Vec3 lit = s.cell >= 8 ? s.lit * (1 - 0.5f * t) : s.lit;
        AddSprite(p.pos, p.size, s.cell, p.angle, lit, s.shade, s.alpha * fade, 1);
    }

    // Back to front on a 32-bit key: depth above, index below.
    sprite_order_.resize(billboards_.size());
    float far = 1;
    for (const Billboard& b : billboards_)
        far = fmaxf(far, b.depth);
    for (size_t i = 0; i < billboards_.size(); ++i) {
        uint32_t key = (uint32_t)(logf(1 + fmaxf(billboards_[i].depth, 0)) / logf(1 + far) * 1048575.0f);
        sprite_order_[i] = (1048575u - std::min(key, 1048575u)) << 12 | (uint32_t)i;
    }
    std::sort(sprite_order_.begin(), sprite_order_.end());
    const float* m = camera.view.m;
    const Vec3 right = V3(m[0], m[4], m[8]), up = V3(m[1], m[5], m[9]);
    out.sprites.clear();
    out.sprites.reserve(billboards_.size() * 4);
    for (uint32_t key : sprite_order_) {
        const Billboard& b = billboards_[key & 4095];
        const AtlasCell& cell = kCells[b.cell];
        float c = cosf(b.angle), s = sinf(b.angle), half = b.size * 0.5f, tall = half * (cell.w > cell.h ? 0.5f : 1.0f);
        Vec3 x = (right * c + up * s) * half, y = (up * c - right * s) * tall;
        SpriteVertex v = {};
        v.lit[0] = Hdr(b.lit.x), v.lit[1] = Hdr(b.lit.y), v.lit[2] = Hdr(b.lit.z), v.lit[3] = Unorm(b.alpha);
        v.shade[0] = Hdr(b.shade.x), v.shade[1] = Hdr(b.shade.y), v.shade[2] = Hdr(b.shade.z),
        v.shade[3] = Unorm(b.fog);
        static const float kCorners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (const auto& corner : kCorners) {
            Vec3 p = b.pos + x * corner[0] + y * corner[1];
            v.x = p.x, v.y = p.y, v.z = p.z;
            v.u = cell.u + cell.w * (0.5f + 0.5f * corner[0]), v.v = cell.v + cell.h * (0.5f - 0.5f * corner[1]);
            out.sprites.push_back(v);
        }
    }
}

void Simulation::BuildGlows(Packet& out) {
    out.glows.clear();
    const float* m = camera.view.m;
    const Vec3 right = V3(m[0], m[4], m[8]), up = V3(m[1], m[5], m[9]), eye = camera.eye;
    auto disc = [&](Vec3 pos, float size, Vec3 color) {
        if (!SphereVisible(frustum_, pos, size)) return;
        Quad(out.glows, pos - right * size, pos + right * size, up * size, up * size, 0, color);
    };
    auto streak = [&](Vec3 a, Vec3 b, float width, float profile, Vec3 color) {
        Vec3 axis = b - a;
        Vec3 side_a = Cross(axis, eye - a), side_b = Cross(axis, eye - b);
        Quad(out.glows, a, b, Normalize(side_a) * width, Normalize(side_b) * width, profile, color);
    };
    for (const Spark& s : sparks_) {
        if (!SphereVisible(frustum_, s.pos, 30)) continue;
        float t = s.age / s.life, distance = Length(s.pos - eye);
        float width = fmaxf(s.width, distance * 0.0007f);
        streak(s.pos - s.vel * 0.03f, s.pos, width, 1, s.color * ((1 - t) * (s.width / width)));
    }
    for (const Vehicle& v : vehicles) {
        if (!(world->lanes[(size_t)v.lane].sets & set)) continue;
        float distance = Length(v.pos - eye);
        if (distance > 7000 || !SphereVisible(frustum_, v.pos, 30)) continue;
        float width = fmaxf(0.9f, distance * 0.0011f);
        bool away = Dot(v.forward, v.pos - eye) > 0;
        Vec3 tail = v.pos - v.forward * 9;
        streak(tail - v.forward * (6 + v.speed * 0.16f), tail, width, 1,
               away ? V3(3.4f, 1.3f, 0.35f) : V3(0.7f, 1.8f, 2.6f));
    }
    for (int i = 0; i < kFighters; ++i) {
        const Fighter& f = fighters[(size_t)i];
        if (f.health <= 0 || !SphereVisible(frustum_, f.pos, 60)) continue;
        Vec3 forward = Normalize(f.vel), side = Normalize(Cross(forward, f.up));
        Vec3 color = i & 1 ? V3(4.5f, 0.5f, 0.12f) : V3(0.8f, 2.4f, 5);
        float width = fmaxf(1.1f, Length(f.pos - eye) * 0.0012f);
        for (int k = -1; k <= 1; k += 2) {
            Vec3 nozzle = f.pos - forward * (i & 1 ? 5.0f : 13.2f) + side * (k * 3.6f);
            streak(nozzle - forward * (10 + f.speed * 0.09f), nozzle, width, 1, color);
        }
        disc(f.pos - forward * 14, width * 4.5f, color * 0.35f);
    }
    for (const Missile& mi : missiles)
        if (mi.life > 0) disc(mi.pos - Normalize(mi.vel) * 5, 7, V3(3.5f, 1.6f, 0.5f));
    for (const Mech& mech : mechs)
        if (mech.thrust > 0.02f && set == kSetCity) {
            Quat turn = QMul(QAxis(V3(0, 1, 0), mech.yaw), QAxis(V3(1, 0, 0), mech.pitch));
            Vec3 down = QRotate(turn, V3(0, -1, 0));
            for (int k = 0; k < 4; ++k) {  // Two back thrusters and two in the feet.
                Vec3 nozzle = mech.pos + QRotate(turn, k < 2 ? V3(k ? 2.4f : -2.4f, 19.6f, -4)
                                                             : V3(k & 1 ? 3.1f : -3.1f, 3, -2.8f));
                float length = (k < 2 ? 30.0f : 20.0f) * mech.thrust * (0.9f + 0.1f * sinf(sim_time_ * 57 + k * 2));
                streak(nozzle + down * length, nozzle, 1.7f, 1, V3(0.7f, 2.0f, 4.5f) * mech.thrust);
                streak(nozzle + down * (length * 0.5f), nozzle, 0.7f, 1, V3(3.5f, 4.5f, 6) * mech.thrust);
                disc(nozzle, 5, V3(0.4f, 1.0f, 2.0f) * mech.thrust);
            }
        }
    if (ship_scale > 0) {  // Cannon glow.
        Quat turn = QMul(QAxis(V3(0, 1, 0), ship_yaw), QAxis(V3(1, 0, 0), ship_pitch));
        Vec3 iris = ship_pos + QRotate(turn, V3(0, -480, -1220)) * ship_scale;
        disc(iris, 900 * ship_scale, V3(0.9f, 0.19f, 0.04f) * (0.5f + 0.8f * beam.level));
    }
    if (beam.level > 0.01f) {
        streak(beam.from, beam.to, beam.width * (3.5f + sinf(sim_time_ * 41)), 1.0f + 1.0f,
               V3(3.2f, 0.7f, 0.14f) * beam.level);
        streak(beam.from, beam.to, beam.width, 2, V3(6, 4.2f, 2.6f) * beam.level);
        disc(beam.to, beam.width * (9 + 1.5f * sinf(sim_time_ * 33)), V3(4, 1.5f, 0.4f) * beam.level);
    }
    if (blast_ > 0.02f) disc(blast_pos_, 300 * blast_, V3(1.5f, 0.55f, 0.15f) * blast_);
}

void Simulation::BuildHud(Packet& out, const float* drones, int drone_count) {
    out.target_count = 0;
    auto target = [&](Vec3 pos, int id) {
        Vec4 c = Transform4(camera.viewproj, pos);
        if (c.w <= 0 || out.target_count >= 12) return;
        float x = c.x / c.w, y = c.y / c.w;
        if (fabsf(x) > 0.97f || fabsf(y) > 0.95f) return;
        float* t = &out.targets[out.target_count++ * 4];
        t[0] = x * 0.5f + 0.5f, t[1] = 0.5f - y * 0.5f, t[2] = Length(pos - camera.eye), t[3] = (float)id;
    };
    for (int i = 0; i < kFighters; ++i)
        if (fighters[(size_t)i].health > 0) target(fighters[(size_t)i].pos, i & 1 ? 2 : 1);
    Vec3 forward = camera.target - camera.eye;
    out.map.clear();
    out.map.insert(out.map.end(), {camera.eye.x, camera.eye.z, atan2f(forward.x, forward.z), 0});
    auto mark = [&](Vec3 pos, float kind) {
        if ((int)out.map.size() < 4 + kMapEntities * 3) out.map.insert(out.map.end(), {pos.x, pos.z, kind});
    };
    for (const Vehicle& v : vehicles)
        if (world->lanes[(size_t)v.lane].sets & set) mark(v.pos, 0);
    for (int i = 0; i < kCitizens; ++i)
        mark(citizens[(size_t)i].pos, 1);
    for (int i = 0; i < kFighters; ++i)
        mark(fighters[(size_t)i].pos, i & 1 ? 3.0f : 2.0f);
    for (const Body& b : physics.drones)
        mark(b.pos, 0);
    for (int i = 0; i < drone_count; ++i)
        mark(V3(drones[i * 6], 0, drones[i * 6 + 2]), 0);
    out.map[3] = (float)((out.map.size() - 4) / 3);
}

void Simulation::Build(Packet& out, const float* drones, int drone_count, float aspect) {
    out.frame = frame_, out.loop_frame = loop_frame_;
    out.shot = shot, out.subtitle = subtitle;
    out.set = set;
    out.time = sim_time_;
    out.look = look;
    out.opaque.clear(), out.static_casters.clear(), out.dynamic_casters.clear();
    BuildCamera(out, aspect);
    BuildStatics(out);
    BuildActors(out, drones, drone_count);
    std::sort(out.opaque.begin(), out.opaque.end(), DrawOrder);
    std::sort(out.dynamic_casters.begin(), out.dynamic_casters.end(), DrawOrder);
    BuildSprites(out);
    BuildGlows(out);
    BuildHud(out, drones, drone_count);

    for (int i = 0; i < kPostCount; ++i)
        out.post[i] = post[i];
    out.lights[0] = {beam.to, 200 + 700 * beam.level, V3(1.8f, 0.6f, 0.17f) * beam.level};
    out.lights[1] = {blast_pos_, 900 * blast_ + 1, V3(2.6f, 1.0f, 0.32f) * blast_};
    // Under the hull the sun is gone except where it slips in below the rim.
    float reach = ship_scale * 2100;
    out.ship_shade[0] = ship_pos.x, out.ship_shade[1] = ship_pos.z;
    out.ship_shade[2] = reach, out.ship_shade[3] = reach * 1.6f;
    out.ship_shade_strength = ship_scale > 0 && set != kSetBridge ? 0.55f * Saturate(1.4f - fabsf(look.sun.y)) : 0;
    for (int i = 0; i < 4; ++i)
        out.shield[i] = shield[i];
    out.shield_level = shield_level;
    out.shield_hit = shield_hit;
    out.particles = (int)(particles_.size() + sparks_.size());
}

}  // namespace bench
