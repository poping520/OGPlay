// Render-packet assembly: cameras, culling and LOD, light assignment, dynamic batches, particle
// geometry, the video texture and HUD targets.
#include <string.h>

#include <algorithm>

#include "audio.h"
#include "sim.h"

namespace bench {

namespace {

constexpr int kBones = 21;

int8_t Q(float v) {
    return (int8_t)lrintf(Clamp(v, -1.0f, 1.0f) * 127.0f);
}

void Quad(std::vector<PVertex>& out, Vec3 center, Vec3 right, Vec3 up, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    Vec3 corners[4] = {center - right - up, center + right - up, center + right + up, center - right + up};
    static const float uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (int k = 0; k < 4; ++k)
        out.push_back({corners[k].x, corners[k].y, corners[k].z, uv[k][0], uv[k][1], r, g, b, a});
}

// Reuse the two distant lamp quads as a continuous ribbon. Evaluate the lane behind
// the vehicle so bends follow the road, without retaining any previous-frame state.
void TrafficTrail(std::vector<PVertex>& out, const Vehicle& v, const Lane& lane, Vec3 eye, float distance) {
    float reach = Smooth((distance - kNearVehicleDistance) / 240.0f);
    float length = Lerpf(14.0f, 35.0f + v.speed * 3.6f, reach);
    float width = 0.75f + distance * 0.0034f;
    bool approaching = Dot(v.forward, eye - v.pos) > 0;
    uint8_t r = approaching ? 36 : 255, g = approaching ? 165 : 30, b = approaching ? 255 : 6;
    Vec3 center = v.pos;
    Vec3 side = Normalize(Cross(v.forward, eye - center)) * width;
    // The second UV range (u + 2) marks the HDR trail in the shared particle shader.
    // Use the radial profile across the strip and fade along its length.
    auto vertex = [&](Vec3 p, float u, float t) { out.push_back({p.x, p.y, p.z, u + 2.0f, t, r, g, b, 255}); };
    float u = 0.5f;
    for (int i = 1; i <= 2; ++i) {
        Vec3 tangent;
        Vec3 next = lane.Eval(v.s - length * (0.5f * i), &tangent);
        next += Normalize(Cross(V3(0, 1, 0), tangent)) * v.lateral;
        Vec3 next_side = Normalize(Cross(tangent, eye - next)) * (width * (1.0f - 0.18f * i));
        if (Dot(side, next_side) < 0) next_side = -next_side;
        float next_u = i == 1 ? 0.32f : 0.0f;
        vertex(center - side, u, 0);
        vertex(center + side, u, 1);
        vertex(next + next_side, next_u, 1);
        vertex(next - next_side, next_u, 0);
        center = next;
        side = next_side;
        u = next_u;
    }
}

int Group(const DrawItem& item) {
    if (item.kind == kItemGround) return 4;
    if (item.kind == kItemSkinned) return 3;
    if (item.material >= kMatFacade0) return 0;
    return item.kind == kItemBatch ? 1 : 2;
}

void SortOpaque(std::vector<DrawItem>& items) {
    std::sort(items.begin(), items.end(), [](const DrawItem& a, const DrawItem& b) {
        int ga = Group(a), gb = Group(b);
        if (ga != gb) return ga < gb;
        if (a.material != b.material) return a.material < b.material;
        if (a.mesh != b.mesh) return a.mesh < b.mesh;
        return a.depth < b.depth;
    });
}

Mat4 BankedFrame(Vec3 pos, Vec3 forward, float bank) {
    Vec3 f = Normalize(forward);
    Vec3 right = Normalize(Cross(V3(0, 1, 0), f));
    Vec3 up = V3(0, 1, 0) * cosf(bank) + right * sinf(bank);
    return Frame(pos, f, up);
}

}  // namespace

void Simulation::Build(Packet& out, const float* drones, int drone_count, float aspect) {
    out.frame = frame_;
    out.loop_frame = loop_frame_;
    out.shot = shot;
    out.subtitle = subtitle;
    out.time = sim_time_;
    out.opaque.clear(), out.reflect.clear(), out.shadow.clear();
    out.holos.clear(), out.cones.clear(), out.bones.clear();
    out.hero_vertices.clear(), out.debris_vertices.clear(), out.drone_vertices.clear();
    out.particles_add.clear(), out.particles_alpha.clear(), out.streaks.clear();

    // Main camera with roll and post-explosion shake.
    CameraState& cam = out.cam;
    cam = camera;
    cam.near_z = 0.5f;
    cam.far_z = 2000.0f;
    if (cam.fov <= 0.01f) cam.fov = 1.0f;
    float shake = shake_ * 0.6f;
    cam.eye += V3(sinf(frame_ * 1.7f), sinf(frame_ * 2.3f + 1.0f), sinf(frame_ * 1.9f + 2.0f)) * shake;
    Vec3 forward = Normalize(cam.target - cam.eye);
    Vec3 right = Normalize(Cross(forward, V3(0, 1, 0)));
    Vec3 up = Cross(right, forward) * cosf(cam.roll) + right * sinf(cam.roll);
    cam.view = LookAt(cam.eye, cam.target, up);
    cam.proj = Perspective(cam.fov, aspect, cam.near_z, cam.far_z);
    cam.viewproj = Mul(cam.proj, cam.view);
    out.prev_viewproj = shot != prev_shot_ ? cam.viewproj : prev_viewproj_;
    prev_viewproj_ = cam.viewproj;
    prev_shot_ = shot;
    Frustum main = FrustumFrom(cam.viewproj);
    Vec3 eye = cam.eye;
    Vec3 cam_right = V3(cam.view.m[0], cam.view.m[4], cam.view.m[8]);
    Vec3 cam_up = V3(cam.view.m[1], cam.view.m[5], cam.view.m[9]);

    // Mirror camera for the wet-ground reflection.
    CameraState& refl = out.reflect_cam;
    refl = cam;
    Mat4 mirror = Identity();
    mirror.m[5] = -1.0f;
    refl.view = Mul(cam.view, mirror);
    refl.eye = V3(eye.x, -eye.y, eye.z);
    refl.viewproj = Mul(cam.proj, refl.view);
    Frustum reflect = FrustumFrom(refl.viewproj);

    // Searchlight under the dropship, with its shadow frustum.
    Mat4 dropship_model = Frame(dropship_pos, dropship_forward, V3(0, 1, 0));
    out.spot_pos = TransformPoint(dropship_model, V3(0, -2.4f, 5.2f));
    out.spot_dir = Normalize(dropship_aim - out.spot_pos);
    out.spot_cos_outer = cosf(0.24f);
    out.spot_cos_inner = cosf(0.16f);
    out.spot_color = V3(1.0f, 0.95f, 0.88f) * 7.0f;
    out.spot_falloff = 1.0f / 3600.0f;
    Vec3 spot_up = fabsf(out.spot_dir.y) > 0.95f ? V3(0, 0, 1) : V3(0, 1, 0);
    out.shadow_viewproj =
        Mul(Perspective(0.24f * 2.2f, 1.0f, 5.0f, 600.0f), LookAt(out.spot_pos, out.spot_pos + out.spot_dir, spot_up));
    Frustum shadow = FrustumFrom(out.shadow_viewproj);

    out.lighting = lighting;
    for (int i = 0; i < kLights; ++i) {
        out.lights[i] = world->lights[(size_t)i];
        out.lights[i].intensity *= light_level[i];
        if ((size_t)i < world->lamps.size()) out.lights[i].color = out.lights[i].color * lighting.lamp_tint;
    }
    out.lights[kLights - 1].pos = explosion_pos_ + V3(0, 4, 0);
    out.lights[kLights - 1].color = V3(1.0f, 0.21f, 0.035f);
    out.lights[kLights - 1].intensity = flash_ * 8.0f;

    auto item = [&](uint8_t kind, int material, const Mesh* mesh, int sub, int batch, const Mat4& model, Vec3 center,
                    float radius, Vec3 tint, float emissive, float gloss) {
        DrawItem d;
        d.kind = kind;
        d.material = (uint8_t)material;
        d.submesh = (uint16_t)sub;
        d.mesh = mesh;
        d.batch = batch;
        d.bones = -1;
        d.depth = Length(center - eye);
        d.model = model;
        d.tint[0] = tint.x, d.tint[1] = tint.y, d.tint[2] = tint.z, d.tint[3] = 1;
        d.params[0] = emissive, d.params[1] = gloss, d.params[2] = d.params[3] = 0;
        if ((emissive > 0 || gloss > 0))
            AssignLights(out.lights, center, radius, d.lights);  // shadow-pass items carry neither and need no lights
        else
            memset(d.lights, 255, sizeof(d.lights));
        return d;
    };
    const Mat4 identity = Identity();

    // Static city batches.
    for (size_t b = 0; b < world->batches.size(); ++b) {
        const StaticBatch& batch = world->batches[b];
        Vec3 center = (batch.lo + batch.hi) * 0.5f;
        float radius = Length(batch.hi - batch.lo) * 0.5f;
        bool facade = batch.material >= kMatFacade0;
        if (BoxVisible(main, batch.lo, batch.hi) && Length(center - eye) - radius < 1900.0f)
            out.opaque.push_back(item(kItemBatch, batch.material, nullptr, 0, (int)b, identity, center, radius,
                                      V3(1, 1, 1), facade ? 1.6f : 2.2f, 0.3f));
        if (BoxVisible(reflect, batch.lo, batch.hi) && Length(center - eye) - radius < 1300.0f)
            out.reflect.push_back(item(kItemBatch, batch.material, nullptr, 0, (int)b, identity, center, radius,
                                       V3(1, 1, 1), facade ? 1.6f : 2.2f, 0.3f));
        if (BoxVisible(shadow, batch.lo, batch.hi))
            out.shadow.push_back(
                item(kItemBatch, batch.material, nullptr, 0, (int)b, identity, center, radius, V3(1, 1, 1), 0, 0));
    }
    for (size_t g = 0; g < world->ground_ranges.size(); ++g) {
        const GroundRange& r = world->ground_ranges[g];
        if (!BoxVisible(main, r.lo, r.hi)) continue;
        Vec3 center = Lerp(r.lo, r.hi, 0.5f);
        // Light the ground around the nearest point to the camera, where the lights are visible.
        Vec3 nearest = V3(Clamp(eye.x, r.lo.x, r.hi.x), 0.3f, Clamp(eye.z, r.lo.z, r.hi.z));
        Vec3 probe =
            Lerp(nearest, V3(Clamp(cam.target.x, r.lo.x, r.hi.x), 0.3f, Clamp(cam.target.z, r.lo.z, r.hi.z)), 0.5f);
        DrawItem d =
            item(kItemGround, r.pavement ? 1 : 0, nullptr, 0, (int)g, identity, center, 30.0f, V3(1, 1, 1), 0, 0.5f);
        AssignLights(out.lights, probe, 40.0f, d.lights);
        d.depth = Length(nearest - eye);
        out.opaque.push_back(d);
    }
    {
        Mat4 model = Translation(world->spire_pos);
        Vec3 center = TransformPoint(model, spire_->center);
        for (size_t s = 0; s < spire_->submeshes.size(); ++s) {
            int material = MaterialFromName(spire_->submeshes[s].material);
            if (SphereVisible(main, center, spire_->radius))
                out.opaque.push_back(item(kItemMesh, material, spire_, (int)s, 0, model, center, spire_->radius,
                                          V3(1, 1, 1), material ? 1.8f : 2.6f, 0.4f));
            if (SphereVisible(reflect, center, spire_->radius))
                out.reflect.push_back(item(kItemMesh, material, spire_, (int)s, 0, model, center, spire_->radius,
                                           V3(1, 1, 1), material ? 1.8f : 2.6f, 0.4f));
        }
    }

    // Vehicles: full meshes nearby, batched light streaks far away.
    out.vehicles_near = 0;
    for (int i = 0; i < kVehicles; ++i) {
        const Vehicle& v = vehicles[(size_t)i];
        float d = Length(v.pos - eye);
        if (d < 22.0f && car_distance_[(size_t)i] >= 22.0f && audio_ && shot != 3) {
            float pan = Clamp(Dot(Normalize(v.pos - eye), cam_right), -1.0f, 1.0f);
            audio_->Trigger(kSoundPassBy, Saturate(1.2f - d / 22.0f), v.speed / 30.0f, pan);
        }
        car_distance_[(size_t)i] = d;
        const Mesh* mesh = car_meshes_[v.model];
        Mat4 model = BankedFrame(v.pos, v.forward, v.bank);
        bool visible = SphereVisible(main, v.pos, 4.0f);
        if (d < (float)kNearVehicleDistance && visible) {
            out.opaque.push_back(item(kItemMesh, kMatPalette, mesh, 0, 0, model, v.pos, 4.0f, v.tint, 2.4f, 0.8f));
            ++out.vehicles_near;
            // Thruster glow under the car.
            Quad(out.streaks, v.pos - V3(0, 0.6f, 0), cam_right * 1.6f, cam_up * 0.5f, 60, 140, 255, 200);
        } else if (visible && d < 1700.0f) {
            TrafficTrail(out.streaks, v, world->lanes[(size_t)v.lane], eye, d);
        }
        if (d < 260.0f && SphereVisible(reflect, v.pos, 4.0f))
            out.reflect.push_back(item(kItemMesh, kMatPalette, mesh, 0, 0, model, v.pos, 4.0f, v.tint, 2.4f, 0.8f));
        if (SphereVisible(shadow, v.pos, 4.0f) && Length(v.pos - out.spot_pos) < 500.0f)
            out.shadow.push_back(item(kItemMesh, kMatPalette, mesh, 0, 0, model, v.pos, 4.0f, v.tint, 0, 0));
    }
    {
        Vec3 police = V3(0.12f, 0.13f, 0.16f);
        if (SphereVisible(main, dropship_pos, 12.0f))
            out.opaque.push_back(
                item(kItemMesh, kMatPalette, dropship_, 0, 0, dropship_model, dropship_pos, 12.0f, police, 2.6f, 0.9f));
        if (SphereVisible(reflect, dropship_pos, 12.0f))
            out.reflect.push_back(
                item(kItemMesh, kMatPalette, dropship_, 0, 0, dropship_model, dropship_pos, 12.0f, police, 2.6f, 0.9f));
    }

    // Crowd with GPU skinning palettes.
    for (int i = 0; i < kCrowd; ++i) {
        const Agent& a = agents[(size_t)i];
        // Block the close-up around a clear circle. Keep steering and animation on their
        // original paths, and use the same staged transform for visibility and shadows.
        Vec3 pos = a.pos;
        if (shot == 3) {
            Vec3 delta = pos - hero_pos;
            float distance = Length(delta);
            if (distance < 3.6f) pos = hero_pos + (distance > 0.001f ? delta * (3.6f / distance) : cam_right * 3.6f);
        }
        Vec3 center = pos + V3(0, 0.9f, 0);
        bool in_main = SphereVisible(main, center, 1.2f) && Length(center - eye) < 170.0f;
        bool in_shadow = SphereVisible(shadow, center, 1.2f);
        if (!in_main && !in_shadow) continue;
        int offset = (int)out.bones.size();
        out.bones.insert(out.bones.end(), palettes_.begin() + (long)i * kBones * 12,
                         palettes_.begin() + (long)(i + 1) * kBones * 12);
        Mat4 model = agent_models_[(size_t)i];
        model.m[12] = pos.x;
        model.m[14] = pos.z;
        DrawItem d = item(kItemSkinned, kMatPalette, crowd_, 0, 0, model, center, 1.2f, a.tint, 2.0f, 0.3f);
        d.bones = offset;
        if (in_main) out.opaque.push_back(d);
        if (in_shadow) out.shadow.push_back(d);
    }
    {
        Mat4 model = Compose(hero_pos, QAxis(V3(0, 1, 0), atan2f(hero_facing.x, hero_facing.z)), V3(1, 1, 1));
        Vec3 center = hero_pos + V3(0, 1, 0);
        out.hero_vertices = hero_vertices_;
        if (SphereVisible(main, center, 1.4f))
            out.opaque.push_back(
                item(kItemHero, kMatPalette, hero_, 0, 0, model, center, 1.4f, V3(1, 1, 1), 3.0f, 0.5f));
        if (SphereVisible(shadow, center, 1.4f))
            out.shadow.push_back(item(kItemHero, kMatPalette, hero_, 0, 0, model, center, 1.4f, V3(1, 1, 1), 0, 0));
    }

    // Debris boxes merged into one dynamic batch.
    {
        static const Vec3 kNormals[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        static const int kSwatches[4] = {15, 21, 20, 130};
        Vec3 lo = V3(1e9f, 1e9f, 1e9f), hi = V3(-1e9f, -1e9f, -1e9f);
        int index = 0;
        for (const Debris& d : debris_) {
            ++index;
            if (d.life <= 0) continue;
            int swatch = kSwatches[index % 4];
            float u = ((float)(swatch % 16) + 0.5f) / 16.0f, v = ((float)(swatch / 16) + 0.5f) / 16.0f;
            for (int f = 0; f < 6; ++f) {
                Vec3 n = kNormals[f];
                Vec3 t = fabsf(n.y) > 0.5f ? V3(1, 0, 0) : V3(0, 1, 0);
                Vec3 b = Cross(n, t);
                for (int k = 0; k < 4; ++k) {
                    float su = (k == 1 || k == 2) ? 1.0f : -1.0f, sv = k >= 2 ? 1.0f : -1.0f;
                    Vec3 local = (n + t * su + b * sv) * 0.5f;
                    local = local * d.size;
                    Vec3 p = d.pos + QRotate(d.rot, local);
                    Vec3 wn = QRotate(d.rot, n);
                    Vertex vert = {};
                    vert.px = p.x, vert.py = p.y, vert.pz = p.z;
                    vert.nx = Q(wn.x), vert.ny = Q(wn.y), vert.nz = Q(wn.z);
                    vert.u = u, vert.v = v;
                    vert.ao = 220, vert.a = 255;
                    out.debris_vertices.push_back(vert);
                }
            }
            lo = V3(fminf(lo.x, d.pos.x), fminf(lo.y, d.pos.y), fminf(lo.z, d.pos.z));
            hi = V3(fmaxf(hi.x, d.pos.x), fmaxf(hi.y, d.pos.y), fmaxf(hi.z, d.pos.z));
        }
        if (!out.debris_vertices.empty() && BoxVisible(main, lo - V3(2, 2, 2), hi + V3(2, 2, 2))) {
            Vec3 center = (lo + hi) * 0.5f;
            DrawItem d = item(kItemDebris, kMatPalette, nullptr, 0, 0, identity, center, Length(hi - lo) * 0.5f + 2,
                              V3(1, 1, 1), 2.5f, 0.4f);
            out.opaque.push_back(d);
            if (BoxVisible(shadow, lo, hi)) out.shadow.push_back(d);
        }
    }

    // Drones from the Java swarm, batched by light colour.
    if (drone_count > kMaxDrones) drone_count = kMaxDrones;
    {
        const Vertex* source = drone_->StaticVertices();
        int counts[2] = {0, 0};
        for (int pass = 0; pass < 2; ++pass) {
            for (int i = pass; i < drone_count; i += 2) {
                const float* s = drones + i * 6;
                Vec3 pos = V3(s[0], s[1], s[2]), vel = V3(s[3], s[4], s[5]);
                Vec3 f = Length(vel) > 0.01f ? vel : V3(0, 0, 1);
                Mat4 model = BankedFrame(pos, V3(f.x, f.y * 0.3f, f.z), Clamp(-vel.x * 0.05f, -0.4f, 0.4f));
                for (uint32_t k = 0; k < drone_->vertex_count; ++k) {
                    Vertex v = source[k];
                    Vec3 p = TransformPoint(model, V3(v.px, v.py, v.pz) * 3.0f);
                    Vec3 n = TransformDir(model, V3(v.nx / 127.0f, v.ny / 127.0f, v.nz / 127.0f));
                    v.px = p.x, v.py = p.y, v.pz = p.z;
                    v.nx = Q(n.x), v.ny = Q(n.y), v.nz = Q(n.z);
                    out.drone_vertices.push_back(v);
                }
                ++counts[pass];
            }
        }
        Vec3 center = world->spire_pos + V3(0, 340, 0);
        for (int pass = 0; pass < 2; ++pass) {
            if (!counts[pass] || !SphereVisible(main, center, 260.0f)) continue;
            DrawItem d = item(kItemDrones, kMatPalette, drone_, counts[pass], pass ? counts[0] : 0, identity, center,
                              260.0f, pass ? V3(1.0f, 0.2f, 0.8f) : V3(0.2f, 0.9f, 1.0f), 3.0f, 0.6f);
            out.opaque.push_back(d);
        }
    }

    // Holograms, two of them showing the live video feed.
    for (size_t h = 0; h < world->holograms.size(); ++h) {
        const Placement& p = world->holograms[h];
        Vec3 scale = p.kind == 0 ? V3(10, 6, 1) : V3(34, 20, 1);
        if (!SphereVisible(main, p.pos, scale.x * 0.6f)) continue;
        HoloItem holo;
        holo.model = Compose(p.pos, QAxis(V3(0, 1, 0), p.yaw), scale);
        int frame_index = (int)((h * 3 + (size_t)(loop_frame_ / 240)) % 8);
        holo.frame[0] = (float)(frame_index % 4) * 0.25f, holo.frame[1] = (float)(frame_index / 4) * 0.5f;
        holo.frame[2] = 0.25f, holo.frame[3] = 0.5f;
        holo.video = h == 8 || h == 9;
        if (holo.video) holo.frame[0] = holo.frame[1] = 0, holo.frame[2] = holo.frame[3] = 1;
        float level = Clamp(light_level[h % kLights], 0.2f, 1.4f);
        holo.tint[0] = lighting.ad_tint.x;
        holo.tint[1] = lighting.ad_tint.y;
        holo.tint[2] = lighting.ad_tint.z;
        holo.tint[3] = 1.5f * level;
        holo.depth = Length(p.pos - eye);
        out.holos.push_back(holo);
    }
    std::sort(out.holos.begin(), out.holos.end(),
              [](const HoloItem& a, const HoloItem& b) { return a.depth > b.depth; });

    // Volumetric cones: plaza lamps, the searchlight and the spire beam.
    auto cone = [&](Vec3 apex, Vec3 dir, float length, float radius, Vec3 color, float intensity) {
        ConeItem c;
        c.model = Compose(apex, QFromTo(V3(0, -1, 0), Normalize(dir)), V3(radius, length, radius));
        c.tint[0] = color.x, c.tint[1] = color.y, c.tint[2] = color.z, c.tint[3] = intensity;
        c.depth = Length(apex + Normalize(dir) * (length * 0.5f) - eye);
        if (SphereVisible(main, apex + Normalize(dir) * (length * 0.5f), length * 0.6f + radius))
            out.cones.push_back(c);
    };
    for (size_t k = 0; k < world->lamps.size(); ++k)
        cone(world->lamps[k].pos, V3(0, -1, 0), 8.3f, 3.4f, out.lights[k].color, 0.16f * light_level[k]);
    float aim_distance = Length(dropship_aim - out.spot_pos);
    cone(out.spot_pos, out.spot_dir, aim_distance * 1.05f, aim_distance * tanf(0.2f), V3(0.85f, 0.9f, 1.0f), 0.22f);
    cone(world->spire_pos + V3(0, 632, 0), V3(0, 1, 0), 900.0f, 16.0f, V3(1.0f, 0.3f, 0.8f),
         0.35f + 0.15f * sinf(sim_time_ * 2.0f));
    std::sort(out.cones.begin(), out.cones.end(),
              [](const ConeItem& a, const ConeItem& b) { return a.depth > b.depth; });

    // Particles: additive glows and sparks, then alpha smoke sorted back to front.
    for (const Particle& p : additive_) {
        float k = p.age / p.life, fade = 1.0f - k;
        uint8_t a = (uint8_t)(p.a * fade);
        if (p.kind == 1) {
            Vec3 axis = Length(p.vel) > 0.01f ? Normalize(p.vel) : V3(0, 1, 0);
            Vec3 side = Normalize(Cross(axis, eye - p.pos)) * p.size;
            Quad(out.particles_add, p.pos, side, axis * (p.size + Length(p.vel) * 0.03f), p.r, p.g, p.b, a);
        } else {
            uint8_t g = (uint8_t)(p.g * (1.0f - 0.5f * k));
            Quad(out.particles_add, p.pos, cam_right * p.size, cam_up * p.size, p.r, g, p.b, a);
        }
    }
    sort_order_.resize(alpha_.size());
    sort_depth_.resize(alpha_.size());
    for (size_t i = 0; i < alpha_.size(); ++i) {
        sort_order_[i] = (int)i;
        sort_depth_[i] = Dot(alpha_[i].pos - eye, forward);
    }
    std::sort(sort_order_.begin(), sort_order_.end(),
              [this](int a, int b) { return sort_depth_[(size_t)a] > sort_depth_[(size_t)b]; });
    for (int i : sort_order_) {
        const Particle& p = alpha_[(size_t)i];
        float k = p.age / p.life;
        uint8_t a = (uint8_t)(p.a * Smooth(k * 6.0f) * (1.0f - k));
        Quad(out.particles_alpha, p.pos, cam_right * p.size, cam_up * p.size, p.r, p.g, p.b, a);
    }
    out.particles = (int)(additive_.size() + alpha_.size());

    // Lightning bolt as a jagged additive strip.
    if (lightning_frames_ > 0) {
        Rng bolt(video_seed_ + (uint32_t)lightning_frames_ / 3);
        Vec3 p = lightning_pos_;
        Vec3 side = Normalize(Cross(V3(0, 1, 0), eye - p)) * 3.0f;
        uint8_t level = (uint8_t)(150 + 105 * (lightning_frames_ % 3 != 1));
        for (int k = 0; k < 28 && p.y > 0; ++k) {
            Vec3 next = p + V3(bolt.Range(-30, 30), -bolt.Range(15, 35), bolt.Range(-30, 30));
            Vec3 mid = (p + next) * 0.5f;
            Quad(out.streaks, mid, side, (next - p) * 0.5f, 200, 210, 255, level);
            p = next;
        }
    }

    // Video feed texture for two wall holograms.
    out.video.resize((size_t)kVideoW * kVideoH);
    {
        int f = loop_frame_;
        // Map texel centres to the original wave phases. Time stays in loop frames.
        auto phase = [](int pixel, int frequency) {
            return (2 * pixel + 1) * frequency / (2 * kVideoScale) - frequency / 2;
        };
        for (int y = 0; y < kVideoH; ++y) {
            uint32_t* row = &out.video[(size_t)y * kVideoW];
            if (y >= kVideoH - kTickerH) {
                const uint32_t* glyphs = &ticker_[(size_t)(y - (kVideoH - kTickerH)) * kVideoW];
                for (int x = 0; x < kVideoW; ++x)
                    row[x] = glyphs[(x + f * 2 * kVideoScale) % kVideoW];
                continue;
            }
            const uint8_t* radius = &video_radius_[(size_t)y * kVideoW];
            int wave_y = video_sine_[(phase(y, 7) - f) & 255];
            bool bar = ((y / kVideoScale + f) & 31) < 2;
            for (int x = 0; x < kVideoW; ++x) {
                int wave = video_sine_[(phase(x, 18) + f * 5) & 255] + wave_y;
                int ring = video_sine_[(radius[x] - f * 8) & 255];
                uint32_t c = video_palette_[(wave + (ring >> 2)) & 255];
                row[x] = bar ? (c >> 1 & 0x7f7f7fu) | 0xff000000u : c;
            }
        }
    }

    // Minimap: vehicles, pedestrians, the dropship and the hero, heading-up around the camera.
    out.map.clear();
    out.map.insert(out.map.end(), {eye.x, eye.z, atan2f(forward.x, forward.z), 0.0f});
    auto mark = [&](Vec3 p, float kind) {
        if ((int)out.map[3] >= kMapEntities) return;
        out.map.insert(out.map.end(), {p.x, p.z, kind});
        out.map[3] += 1;
    };
    for (int i = 0; i < kVehicles; ++i)
        mark(vehicles[(size_t)i].pos, i == hero_car ? 3.0f : 0.0f);
    for (int i = 0; i < kCrowd; ++i)
        mark(agents[(size_t)i].pos, 1.0f);
    mark(dropship_pos, 2.0f);
    mark(hero_pos, 3.0f);

    // HUD targets.
    out.target_count = 0;
    auto target = [&](Vec3 p, float id) {
        if (out.target_count >= 12) return;
        Vec4 c = Transform4(cam.viewproj, p);
        if (c.w <= 0.5f) return;
        float x = c.x / c.w, y = c.y / c.w;
        if (fabsf(x) > 0.92f || fabsf(y) > 0.8f) return;
        float* t = &out.targets[out.target_count++ * 4];
        t[0] = x * 0.5f + 0.5f, t[1] = 0.5f - y * 0.5f, t[2] = Length(p - eye), t[3] = id;
    };
    target(vehicles[(size_t)hero_car].pos, 1);
    target(dropship_pos, 2);
    target(hero_pos + V3(0, 2.1f, 0), 3);
    target(world->spire_pos + V3(0, 630, 0), 4);
    for (int i = 1; i < kVehicles && out.target_count < 12; i += 17)
        target(vehicles[(size_t)i].pos, 10.0f + (float)i);

    SortOpaque(out.opaque);
    SortOpaque(out.reflect);
    SortOpaque(out.shadow);
    for (int i = 0; i < kPostCount; ++i)
        out.post[i] = post[i];
    out.post[kLetterbox] = post[kLetterbox] > 0 ? fmaxf(0.0f, (1.0f - aspect / 2.39f) * 0.5f) * post[kLetterbox] : 0;
    out.post[kFlash] = post[kFlash] + flash_ * 0.35f;
    out.post[kSkyFlash] = post[kSkyFlash] + sky_flash_;
}

}  // namespace bench
