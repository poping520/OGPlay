#include "renderer.h"

#include <GLES2/gl2ext.h>
#include <string.h>
#include <time.h>

#include "shaders.h"

namespace bench {

namespace {

constexpr int kQuadCapacity = 8192;

double NowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

GLuint MakeBuffer(GLenum target, size_t size, const void* data, GLenum usage) {
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(target, buffer);
    glBufferData(target, (GLsizeiptr)size, data, usage);
    return buffer;
}

int8_t Q(float v) {
    return (int8_t)lrintf(Clamp(v, -1.0f, 1.0f) * 127.0f);
}

uint8_t U8(float v) {
    return (uint8_t)lrintf(Saturate(v) * 255.0f);
}

// Split tone in display space. Leave black and white anchored and contrast to the tone mapper.
void BuildLut(std::vector<uint32_t>& lut) {
    lut.resize(256 * 16);
    for (int g = 0; g < 16; ++g)
        for (int b = 0; b < 16; ++b)
            for (int r = 0; r < 16; ++r) {
                Vec3 c = V3(r / 15.0f, g / 15.0f, b / 15.0f);
                float luma = 0.299f * c.x + 0.587f * c.y + 0.114f * c.z;
                float weight = 4.0f * luma * (1.0f - luma);
                Vec3 tint =
                    Lerp(V3(-0.012f, 0.014f, 0.048f), V3(0.046f, 0.014f, -0.026f), Smooth((luma - 0.28f) / 0.48f));
                c += tint * weight;
                lut[(size_t)g * 256 + b * 16 + r] =
                    (uint32_t)U8(c.x) | ((uint32_t)U8(c.y) << 8) | ((uint32_t)U8(c.z) << 16) | 0xff000000u;
            }
}

}  // namespace

bool Renderer::Init(AAssetManager* assets, Pack* pack, World* world, GLuint ads_texture, std::string& error) {
    pack_ = pack;
    world_ = world;
    ads_ = ads_texture;
    // A new context: earlier GL names are gone, so forget them without deleting.
    width_ = height_ = 0;
    Target* targets[] = {&scene_,      &reflect_,    &shadow_,    &half_[0],   &half_[1],      &half_[2],
                         &quarter_[0], &quarter_[1], &eighth_[0], &eighth_[1], &sixteenth_[0], &sixteenth_[1]};
    for (Target* t : targets)
        *t = Target();
    crowd_ = pack->FindMesh("crowd");
    hero_ = pack->FindMesh("hero");
    drone_ = pack->FindMesh("drone");
    gfx_.Invalidate();
    const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (!extensions || !strstr(extensions, "GL_OES_compressed_ETC1_RGB8_texture")) {
        error = "GL_OES_compressed_ETC1_RGB8_texture is required";
        return false;
    }

    const std::string lit = std::string(kAtmosphere) + kLitFragment;
    const std::string sky = std::string(kAtmosphere) + kSkyFragment;
    struct Spec {
        ProgramId id;
        const char* defines;
        const char* vs;
        const char* fs;
    } specs[] = {
        {kPaletteMain, "#define SHADOWED\n", kLitVertex, lit.c_str()},
        {kPaletteReflect, "#define REFLECTED\n", kLitVertex, lit.c_str()},
        {kFacadeMain, "#define FACADE\n#define SHADOWED\n", kLitVertex, lit.c_str()},
        {kFacadeReflect, "#define FACADE\n#define REFLECTED\n", kLitVertex, lit.c_str()},
        {kSkinnedMain, "#define SKINNED\n#define SHADOWED\n", kLitVertex, lit.c_str()},
        {kGround, "#define GROUND\n#define SHADOWED\n", kLitVertex, lit.c_str()},
        {kDepth, "", kDepthVertex, kDepthFragment},
        {kDepthSkinned, "#define SKINNED\n", kDepthVertex, kDepthFragment},
        {kSky, "", kSkyVertex, sky.c_str()},
        {kSkyReflect, "#define REFLECTED\n", kSkyVertex, sky.c_str()},
        {kHolo, "", kHoloVertex, kHoloFragment},
        {kCone, "", kConeVertex, kConeFragment},
        {kParticleAdd, "", kParticleVertex, kParticleFragment},
        {kParticleSmoke, "#define SMOKE\n", kParticleVertex, kParticleFragment},
        {kRain, "", kRainVertex, kRainFragment},
        {kDownsample, "", kQuadVertex, kDownsampleFragment},
        {kBlur, "", kQuadVertex, kBlurFragment},
        {kCopy, "", kQuadVertex, kCopyFragment},
        {kComposite, "", kQuadVertex, kCompositeFragment},
    };

    for (const Spec& spec : specs)
        if (!LinkProgram(programs_[spec.id], spec.defines, spec.vs, spec.fs, error)) return false;

    pack->Upload();

    struct Named {
        Texture* texture;
        const char* name;
        bool repeat;
    } textures[] = {{&palette_, "palette", false},
                    {&facades_[0], "facade0", true},
                    {&facades_[1], "facade1", true},
                    {&facades_[2], "facade2", true},
                    {&facades_[3], "facade3", true},
                    {&glows_[0], "facade0_glow", true},
                    {&glows_[1], "facade1_glow", true},
                    {&glows_[2], "facade2_glow", true},
                    {&glows_[3], "facade3_glow", true},
                    {&sky_, "sky", true},
                    {&asphalt_, "asphalt", true},
                    {&pavement_, "pavement", true},
                    {&wet_, "wet", true}};

    for (const Named& t : textures) {
        if (t.texture->levels.empty() && !LoadTexture(assets, t.name, *t.texture, error)) return false;
        UploadTexture(*t.texture, t.repeat);
    }

    for (StaticBatch& batch : world->batches) {
        batch.vbo =
            MakeBuffer(GL_ARRAY_BUFFER, batch.vertices.size() * sizeof(Vertex), batch.vertices.data(), GL_STATIC_DRAW);
        batch.ibo = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, batch.indices.size() * 2, batch.indices.data(), GL_STATIC_DRAW);
    }
    ground_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, world->ground_vertices.size() * sizeof(Vertex),
                             world->ground_vertices.data(), GL_STATIC_DRAW);
    ground_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, world->ground_indices.size() * 2, world->ground_indices.data(),
                             GL_STATIC_DRAW);

    // Sky dome.
    {
        std::vector<float> v;
        std::vector<uint16_t> idx;
        const int slices = 32, stacks = 16;
        for (int i = 0; i <= stacks; ++i) {
            float phi = (float)i / stacks * kPi;
            for (int j = 0; j <= slices; ++j) {
                float theta = (float)j / slices * kTau;
                v.push_back(sinf(phi) * cosf(theta)), v.push_back(cosf(phi)), v.push_back(sinf(phi) * sinf(theta));
            }
        }
        for (int i = 0; i < stacks; ++i)
            for (int j = 0; j < slices; ++j) {
                uint16_t a = (uint16_t)(i * (slices + 1) + j), b = (uint16_t)(a + slices + 1);
                idx.insert(idx.end(), {a, b, (uint16_t)(a + 1), (uint16_t)(a + 1), b, (uint16_t)(b + 1)});
            }
        sky_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, v.size() * 4, v.data(), GL_STATIC_DRAW);
        sky_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, idx.size() * 2, idx.data(), GL_STATIC_DRAW);
        sky_indices_ = (int)idx.size();
    }
    // Unit cone: apex at the origin, base ring at y = -1.
    {
        std::vector<Vertex> v;
        std::vector<uint16_t> idx;
        const int segments = 24;
        for (int j = 0; j <= segments; ++j) {
            float a = (float)j / segments * kTau;
            Vec3 n = Normalize(V3(cosf(a), 0.35f, sinf(a)));
            for (int ring = 0; ring < 2; ++ring) {
                Vertex vert = {};
                float r = ring ? 1.0f : 0.04f;
                vert.px = cosf(a) * r, vert.py = ring ? -1.0f : 0.0f, vert.pz = sinf(a) * r;
                vert.nx = Q(n.x), vert.ny = Q(n.y), vert.nz = Q(n.z);
                vert.u = (float)j / segments, vert.v = (float)ring;
                v.push_back(vert);
            }
        }
        for (int j = 0; j < segments; ++j) {
            uint16_t a = (uint16_t)(j * 2);
            idx.insert(idx.end(), {a, (uint16_t)(a + 1), (uint16_t)(a + 2), (uint16_t)(a + 2), (uint16_t)(a + 1),
                                   (uint16_t)(a + 3)});
        }
        cone_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, v.size() * sizeof(Vertex), v.data(), GL_STATIC_DRAW);
        cone_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, idx.size() * 2, idx.data(), GL_STATIC_DRAW);
        cone_indices_ = (int)idx.size();
    }
    {
        Vertex quad[4] = {};
        const float corners[4][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}, {0.5f, 0.5f}};
        for (int k = 0; k < 4; ++k) {
            quad[k].px = corners[k][0], quad[k].py = corners[k][1];
            quad[k].u = corners[k][0] + 0.5f, quad[k].v = 0.5f - corners[k][1];
            quad[k].nz = 127;
        }
        quad_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        const float screen[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
        screen_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, sizeof(screen), screen, GL_STATIC_DRAW);
    }
    {
        Rng rng(0x7a1d);
        std::vector<float> rain;
        rain.reserve((size_t)kRainStreaks * 6 * 5);
        static const float corners[6][2] = {{0, -1}, {1, -1}, {1, 1}, {0, -1}, {1, 1}, {0, 1}};
        for (int i = 0; i < kRainStreaks; ++i) {
            float x = rng.Unit(), y = rng.Unit(), z = rng.Unit();
            for (const auto& c : corners)
                rain.insert(rain.end(), {x, y, z, c[0], c[1]});
        }
        rain_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, rain.size() * 4, rain.data(), GL_STATIC_DRAW);
    }
    {
        std::vector<uint16_t> idx;
        idx.reserve(kQuadCapacity * 6);
        for (int q = 0; q < kQuadCapacity; ++q) {
            uint16_t b = (uint16_t)(q * 4);
            idx.insert(idx.end(), {b, (uint16_t)(b + 1), (uint16_t)(b + 2), b, (uint16_t)(b + 2), (uint16_t)(b + 3)});
        }
        particle_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, idx.size() * 2, idx.data(), GL_STATIC_DRAW);
        drone_vertices_per_ = (int)drone_->vertex_count;
        drone_indices_per_ = (int)drone_->index_count;
        std::vector<uint16_t> drones;
        for (int d = 0; d < kMaxDrones; ++d)
            for (uint32_t k = 0; k < drone_->index_count; ++k)
                drones.push_back((uint16_t)(drone_->indices[k] + d * drone_vertices_per_));
        drone_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, drones.size() * 2, drones.data(), GL_STATIC_DRAW);
    }
    hero_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, hero_->vertex_count * sizeof(Vertex), nullptr, GL_STREAM_DRAW);
    debris_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, 64, nullptr, GL_STREAM_DRAW);
    drone_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, 64, nullptr, GL_STREAM_DRAW);
    add_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, 64, nullptr, GL_STREAM_DRAW);
    alpha_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, 64, nullptr, GL_STREAM_DRAW);
    streak_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, 64, nullptr, GL_STREAM_DRAW);
    std::vector<uint32_t> lut;
    BuildLut(lut);
    lut_ = CreateTexture(256, 16, GL_RGBA, lut.data(), false, false);
    video_ = CreateTexture(kVideoW, kVideoH, GL_RGBA, nullptr, false, false);
    for (int& p : program_pass_)
        p = -1;
    GLenum status = glGetError();
    if (status != GL_NO_ERROR) {
        char message[64];
        snprintf(message, sizeof(message), "GL setup failed: 0x%04x", status);
        error = message;
        return false;
    }
    gfx_.Invalidate();
    return true;
}

void Renderer::Resize(int width, int height) {
    if (width == width_ && height == height_) return;
    width_ = width, height_ = height;
    Target* all[] = {&scene_,      &reflect_,    &shadow_,    &half_[0],   &half_[1],      &half_[2],
                     &quarter_[0], &quarter_[1], &eighth_[0], &eighth_[1], &sixteenth_[0], &sixteenth_[1]};
    for (Target* t : all)
        DestroyTarget(*t);
    auto dim = [](int v, int d) { return v / d > 1 ? v / d : 1; };
    CreateTarget(scene_, width, height, true, true);
    CreateTarget(reflect_, dim(width, 2), dim(height, 2), true, true);
    CreateTarget(shadow_, kShadowSize, kShadowSize, true, false);
    for (Target& t : half_)
        CreateTarget(t, dim(width, 2), dim(height, 2), false, true);
    for (Target& t : quarter_)
        CreateTarget(t, dim(width, 4), dim(height, 4), false, true);
    for (Target& t : eighth_)
        CreateTarget(t, dim(width, 8), dim(height, 8), false, true);
    for (Target& t : sixteenth_)
        CreateTarget(t, dim(width, 16), dim(height, 16), false, true);
    gfx_.Invalidate();
}

void Renderer::BindLayout(GLuint vbo, int stride, bool skinned, bool positions_only) {
    int kind = (skinned ? 1 : 0) | (positions_only ? 2 : 0);
    gfx_.BindArray(vbo);
    if (bound_layout_vbo_ == vbo && bound_layout_kind_ == kind) return;
    bound_layout_vbo_ = vbo;
    bound_layout_kind_ = kind;
    uint32_t mask = 1u << kPos;
    if (!positions_only) mask |= (1u << kNormal) | (1u << kUv) | (1u << kColor);
    if (skinned) mask |= (1u << kBones) | (1u << kWeights);
    gfx_.EnableAttribs(mask);
    gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, stride, 0);
    if (!positions_only) {
        gfx_.Pointer(kNormal, 4, GL_BYTE, GL_TRUE, stride, 12);
        gfx_.Pointer(kUv, 2, GL_FLOAT, GL_FALSE, stride, 16);
        gfx_.Pointer(kColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, 24);
    }
    if (skinned) {
        gfx_.Pointer(kBones, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, 28);
        gfx_.Pointer(kWeights, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, 32);
    }
}

void Renderer::SetGlobals(const Program& p, PassKind pass, const Packet& packet) {
    const CameraState& cam = pass == kReflectPass ? packet.reflect_cam : packet.cam;
    const Mat4& viewproj = pass == kShadowPass ? packet.shadow_viewproj : cam.viewproj;
    gfx_.UMat4(p, uViewProj, viewproj.m);
    if (pass == kShadowPass) return;
    float flash = packet.post[kSkyFlash];
    gfx_.U3f(p, uEye, cam.eye.x, cam.eye.y, cam.eye.z);
    const Lighting& light = packet.lighting;
    Vec3 lightning = V3(0.20f, 0.27f, 0.42f) * flash;
    Vec3 sky = light.sky + lightning;
    Vec3 fog = light.fog + lightning;
    Vec3 moon = light.moon_color + V3(0.57f, 0.68f, 0.92f) * flash;
    gfx_.U3f(p, uMoonDir, light.moon_dir.x, light.moon_dir.y, light.moon_dir.z);
    gfx_.U3f(p, uMoonColor, moon.x, moon.y, moon.z);
    gfx_.U3f(p, uAmbSky, sky.x, sky.y, sky.z);
    gfx_.U3f(p, uAmbGround, light.ground.x, light.ground.y, light.ground.z);
    gfx_.U4f(p, uFogColor, fog.x, fog.y, fog.z, 1.0f);
    gfx_.U4f(p, uFog, packet.post[kFogDensity], packet.post[kFogHeight], cam.near_z,
             1.0f / logf(cam.far_z / cam.near_z));
    gfx_.U1f(p, uTime, packet.time);
    gfx_.U4f(p, uScreen, 1.0f / (float)width_, 1.0f / (float)height_, 0, 0);
    gfx_.U4f(p, uSpotPos, packet.spot_pos.x, packet.spot_pos.y, packet.spot_pos.z, packet.spot_cos_outer);
    gfx_.U4f(p, uSpotDir, packet.spot_dir.x, packet.spot_dir.y, packet.spot_dir.z, packet.spot_cos_inner);
    gfx_.U4f(p, uSpotColor, packet.spot_color.x, packet.spot_color.y, packet.spot_color.z, packet.spot_falloff);
    if (p.u[uTex3] >= 0) gfx_.BindTexture(2, wet_.id);
    if (p.u[uShadowMat] >= 0) {
        // Bias matrix folded in by the shader (xyz/w * 0.5 + 0.5).
        gfx_.UMat4(p, uShadowMat, packet.shadow_viewproj.m);
        gfx_.BindTexture(3, shadow_.color);
    }
}

void Renderer::DrawItems(const std::vector<DrawItem>& items, PassKind pass, const Packet& packet) {
    float light_pos[16], light_color[16];
    for (const DrawItem& d : items) {
        ProgramId id;
        bool skinned = d.kind == kItemSkinned;
        if (pass == kShadowPass) {
            id = skinned ? kDepthSkinned : kDepth;
        } else if (d.kind == kItemGround) {
            id = kGround;
        } else if (skinned) {
            if (pass == kReflectPass) continue;
            id = kSkinnedMain;
        } else if (d.material >= kMatFacade0) {
            id = pass == kMainPass ? kFacadeMain : kFacadeReflect;
        } else {
            id = pass == kMainPass ? kPaletteMain : kPaletteReflect;
        }
        const Program& p = programs_[id];
        gfx_.UseProgram(p);
        if (program_pass_[id] != pass_serial_) {
            program_pass_[id] = pass_serial_;
            SetGlobals(p, pass, packet);
        }
        bool depth_only = pass == kShadowPass;
        if (!depth_only) {
            if (d.kind == kItemGround) {
                gfx_.BindTexture(0, d.material ? pavement_.id : asphalt_.id);
                gfx_.BindTexture(1, reflect_.color);
            } else if (d.material >= kMatFacade0) {
                gfx_.BindTexture(0, facades_[d.material - kMatFacade0].id);
                gfx_.BindTexture(1, glows_[d.material - kMatFacade0].id);
            } else {
                gfx_.BindTexture(0, palette_.id);
            }
        }
        // Geometry source.
        GLuint vbo = 0, ibo = 0;
        int count = 0;
        size_t offset = 0;
        int stride = 28;
        switch (d.kind) {
        case kItemMesh: {
            const Submesh& sub = d.mesh->submeshes[d.submesh];
            vbo = d.mesh->vbo, ibo = d.mesh->ibo, count = (int)sub.count, offset = sub.first * 2;
            break;
        }
        case kItemBatch: {
            const StaticBatch& b = world_->batches[(size_t)d.batch];
            vbo = b.vbo, ibo = b.ibo, count = (int)b.indices.size();
            break;
        }
        case kItemGround: {
            const GroundRange& r = world_->ground_ranges[(size_t)d.batch];
            vbo = ground_vbo_, ibo = ground_ibo_, count = (int)r.count, offset = r.first * 2;
            break;
        }
        case kItemSkinned: vbo = crowd_->vbo, ibo = crowd_->ibo, count = (int)crowd_->index_count, stride = 36; break;
        case kItemHero: vbo = hero_vbo_, ibo = hero_->ibo, count = (int)hero_->index_count; break;
        case kItemDebris:
            vbo = debris_vbo_, ibo = particle_ibo_, count = (int)(packet.debris_vertices.size() / 4 * 6);
            break;
        case kItemDrones:
            vbo = drone_vbo_, ibo = drone_ibo_, count = d.submesh * drone_indices_per_;
            offset = (size_t)d.batch * drone_indices_per_ * 2;
            break;
        }
        BindLayout(vbo, stride, skinned, depth_only);
        gfx_.BindElements(ibo);
        gfx_.UMat4(p, uModel, d.model.m);
        if (skinned) gfx_.U4fv(p, uBones, 63, &packet.bones[(size_t)d.bones]);
        if (!depth_only) {
            gfx_.U4f(p, uTint, d.tint[0], d.tint[1], d.tint[2], d.tint[3]);
            gfx_.U4f(p, uParams, d.params[0], d.params[1], d.material ? 1.0f / 12.0f : 1.0f / 16.0f,
                     d.kind == kItemHero ? 1.0f : 0.0f);
            for (int k = 0; k < kLightsPerDraw; ++k) {
                float* lp = light_pos + k * 4;
                float* lc = light_color + k * 4;
                if (d.lights[k] == 255) {
                    lp[0] = 0, lp[1] = -1e4f, lp[2] = 0, lp[3] = 1;
                    lc[0] = lc[1] = lc[2] = lc[3] = 0;
                    continue;
                }
                const Light& l = packet.lights[d.lights[k]];
                lp[0] = l.pos.x, lp[1] = l.pos.y, lp[2] = l.pos.z, lp[3] = 1.0f / (l.radius * l.radius);
                lc[0] = l.color.x * l.intensity, lc[1] = l.color.y * l.intensity, lc[2] = l.color.z * l.intensity;
                lc[3] = 0;
            }
            gfx_.U4fv(p, uLightPos, 4, light_pos);
            gfx_.U4fv(p, uLightColor, 4, light_color);
        }
        if (count > 0) gfx_.DrawElements(GL_TRIANGLES, count, offset);
    }
}

void Renderer::DrawSky(const Packet& packet, PassKind pass) {
    ProgramId id = pass == kReflectPass ? kSkyReflect : kSky;
    const Program& p = programs_[id];
    gfx_.SetDepth(false, false);
    gfx_.SetBlend(Blend::kNone);
    gfx_.UseProgram(p);
    SetGlobals(p, pass, packet);
    gfx_.U4f(p, uParams, packet.post[kSkyFlash], packet.time * 0.002f, 0, 0);
    gfx_.BindTexture(0, sky_.id);
    bound_layout_vbo_ = 0;
    gfx_.BindArray(sky_vbo_);
    gfx_.EnableAttribs(1u << kPos);
    gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, 12, 0);
    gfx_.BindElements(sky_ibo_);
    gfx_.DrawElements(GL_TRIANGLES, sky_indices_, 0);
}

void Renderer::DrawTransparents(const Packet& packet) {
    const CameraState& cam = packet.cam;
    gfx_.SetDepth(true, false);
    bound_layout_vbo_ = 0;
    // Volumetric cones.
    if (!packet.cones.empty()) {
        const Program& p = programs_[kCone];
        gfx_.SetBlend(Blend::kAddKeepAlpha);
        gfx_.UseProgram(p);
        gfx_.UMat4(p, uViewProj, cam.viewproj.m);
        gfx_.U3f(p, uEye, cam.eye.x, cam.eye.y, cam.eye.z);
        gfx_.U1f(p, uTime, packet.time);
        gfx_.BindTexture(2, wet_.id);
        BindLayout(cone_vbo_, 28, false, false);
        gfx_.BindElements(cone_ibo_);
        for (const ConeItem& c : packet.cones) {
            gfx_.UMat4(p, uModel, c.model.m);
            gfx_.U4fv(p, uTint, 1, c.tint);
            gfx_.DrawElements(GL_TRIANGLES, cone_indices_, 0);
        }
    }
    // Holograms.
    if (!packet.holos.empty()) {
        const Program& p = programs_[kHolo];
        gfx_.SetBlend(Blend::kAddKeepAlpha);
        gfx_.UseProgram(p);
        gfx_.UMat4(p, uViewProj, cam.viewproj.m);
        gfx_.U3f(p, uEye, cam.eye.x, cam.eye.y, cam.eye.z);
        gfx_.U1f(p, uTime, packet.time);
        gfx_.U4f(p, uFog, packet.post[kFogDensity], 0, 0, 0);
        BindLayout(quad_vbo_, 28, false, false);
        for (const HoloItem& h : packet.holos) {
            gfx_.BindTexture(0, h.video ? video_ : ads_);
            gfx_.UMat4(p, uModel, h.model.m);
            gfx_.U4fv(p, uParams, 1, h.frame);
            gfx_.U4fv(p, uTint, 1, h.tint);
            gfx_.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }
    bound_layout_vbo_ = 0;
    auto particles = [&](GLuint vbo, size_t vertices, ProgramId id, Blend blend) {
        if (!vertices) return;
        const Program& p = programs_[id];
        gfx_.SetBlend(blend);
        gfx_.UseProgram(p);
        gfx_.UMat4(p, uViewProj, cam.viewproj.m);
        gfx_.BindTexture(2, wet_.id);
        gfx_.BindArray(vbo);
        gfx_.EnableAttribs((1u << kPos) | (1u << kUv) | (1u << kColor));
        gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, 24, 0);
        gfx_.Pointer(kUv, 2, GL_FLOAT, GL_FALSE, 24, 12);
        gfx_.Pointer(kColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, 24, 20);
        gfx_.BindElements(particle_ibo_);
        int quads = (int)(vertices / 4);
        if (quads > kQuadCapacity) quads = kQuadCapacity;
        gfx_.DrawElements(GL_TRIANGLES, quads * 6, 0);
    };
    particles(alpha_vbo_, packet.particles_alpha.size(), kParticleSmoke, Blend::kAlphaKeepAlpha);
    particles(add_vbo_, packet.particles_add.size(), kParticleAdd, Blend::kAddKeepAlpha);
    particles(streak_vbo_, packet.streaks.size(), kParticleAdd, Blend::kAddKeepAlpha);
    // GPU-animated rain.
    if (packet.post[kRain] > 0.01f) {
        const Program& p = programs_[kRain];
        gfx_.SetBlend(Blend::kAddKeepAlpha);
        gfx_.UseProgram(p);
        gfx_.UMat4(p, uViewProj, cam.viewproj.m);
        gfx_.U3f(p, uEye, cam.eye.x, cam.eye.y, cam.eye.z);
        gfx_.U1f(p, uTime, packet.time);
        const Vec3& moon = packet.lighting.moon_dir;
        gfx_.U4f(p, uParams, packet.post[kRain] * 0.30f, moon.x, moon.y, moon.z);
        gfx_.U4f(p, uTint, 0.55f, 0.62f, 0.8f, 1.0f);
        gfx_.BindArray(rain_vbo_);
        gfx_.EnableAttribs((1u << kPos) | (1u << kUv));
        gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, 20, 0);
        gfx_.Pointer(kUv, 2, GL_FLOAT, GL_FALSE, 20, 12);
        gfx_.DrawArrays(GL_TRIANGLES, 0, kRainStreaks * 6);
    }
    bound_layout_vbo_ = 0;
}

void Renderer::FullScreen(const Program& p) {
    (void)p;
    bound_layout_vbo_ = 0;
    gfx_.BindArray(screen_vbo_);
    gfx_.EnableAttribs(1u << kPos);
    gfx_.Pointer(kPos, 2, GL_FLOAT, GL_FALSE, 8, 0);
    gfx_.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Renderer::Blit(const Target& from, const Target& to, ProgramId program, float threshold, bool blur_x, bool add) {
    const Program& p = programs_[program];
    gfx_.Framebuffer(to.fbo, to.width, to.height);
    gfx_.SetBlend(add ? Blend::kAdd : Blend::kNone);
    gfx_.UseProgram(p);
    gfx_.BindTexture(0, from.color);
    if (program == kDownsample)
        gfx_.U4f(p, uParams, 1.0f / (float)from.width, 1.0f / (float)from.height, threshold, 1.2f);
    else if (program == kBlur)
        gfx_.U4f(p, uParams, blur_x ? 1.0f / (float)to.width : 0.0f, blur_x ? 0.0f : 1.0f / (float)to.height, 0, 0);
    else
        gfx_.U4f(p, uParams, 1.0f, 0, 0, 0);
    FullScreen(p);
}

void Renderer::Post(const Packet& packet) {
    gfx_.SetDepth(false, false);
    Blit(scene_, half_[0], kDownsample, -1.0f, false, false);
    Blit(half_[0], half_[1], kBlur, 0, true, false);
    Blit(half_[1], half_[2], kBlur, 0, false, false);
    Blit(half_[0], quarter_[0], kDownsample, packet.post[kBloomThreshold], false, false);
    Blit(quarter_[0], eighth_[0], kDownsample, -1.0f, false, false);
    Blit(eighth_[0], sixteenth_[0], kDownsample, -1.0f, false, false);
    Target* levels[3][2] = {{&sixteenth_[0], &sixteenth_[1]}, {&eighth_[0], &eighth_[1]}, {&quarter_[0], &quarter_[1]}};
    for (auto& level : levels) {
        Blit(*level[0], *level[1], kBlur, 0, true, false);
        Blit(*level[1], *level[0], kBlur, 0, false, false);
    }
    Blit(sixteenth_[0], eighth_[0], kCopy, 0, false, true);
    Blit(eighth_[0], quarter_[0], kCopy, 0, false, true);

    const Program& p = programs_[kComposite];
    gfx_.Framebuffer(0, width_, height_);
    gfx_.SetBlend(Blend::kNone);
    gfx_.UseProgram(p);
    gfx_.BindTexture(0, scene_.color);
    gfx_.BindTexture(1, quarter_[0].color);
    gfx_.BindTexture(2, half_[2].color);
    gfx_.BindTexture(3, lut_);
    const float* post = packet.post;
    const CameraState& cam = packet.cam;
    gfx_.U4f(p, uPost0, post[kExposure], post[kBloom], post[kFocus], post[kFocusRange]);
    gfx_.U4f(p, uPost1, post[kMotionBlur], post[kLetterbox], post[kFade], post[kFlash]);
    gfx_.U1f(p, uTime, (float)(packet.loop_frame % 97));
    gfx_.U4f(p, uPost2, post[kGrain], post[kVignette], post[kAberration], post[kSaturation]);
    gfx_.U4f(p, uPost3, post[kDof], (float)width_ / (float)height_, cam.near_z, 1.0f / logf(cam.far_z / cam.near_z));
    Mat4 inverse = Inverse(cam.viewproj);
    gfx_.UMat4(p, uInvViewProj, inverse.m);
    gfx_.UMat4(p, uPrevViewProj, packet.prev_viewproj.m);
    gfx_.U3f(p, uEye, cam.eye.x, cam.eye.y, cam.eye.z);
    FullScreen(p);
}

void Renderer::Render(const Packet& packet) {
    double t0 = NowMs();
    gfx_.Invalidate();
    gfx_.c = Counters();
    bound_layout_vbo_ = 0;
    gfx_.SetCull(false);
    // Streamed geometry and the video texture.
    gfx_.BindArray(hero_vbo_);
    gfx_.BufferSubData(GL_ARRAY_BUFFER, 0, packet.hero_vertices.size() * sizeof(Vertex), packet.hero_vertices.data());

    struct Stream {
        GLuint vbo;
        const void* data;
        size_t bytes;
    } streams[] = {{debris_vbo_, packet.debris_vertices.data(), packet.debris_vertices.size() * sizeof(Vertex)},
                   {drone_vbo_, packet.drone_vertices.data(), packet.drone_vertices.size() * sizeof(Vertex)},
                   {add_vbo_, packet.particles_add.data(), packet.particles_add.size() * sizeof(PVertex)},
                   {alpha_vbo_, packet.particles_alpha.data(), packet.particles_alpha.size() * sizeof(PVertex)},
                   {streak_vbo_, packet.streaks.data(), packet.streaks.size() * sizeof(PVertex)}};

    for (const Stream& s : streams) {
        if (!s.bytes) continue;
        gfx_.BindArray(s.vbo);
        gfx_.BufferData(GL_ARRAY_BUFFER, s.bytes, s.data, GL_STREAM_DRAW);
    }
    gfx_.BindTexture(0, video_);
    gfx_.TexSubImage(kVideoW, kVideoH, packet.video.data());
    double t1 = NowMs();

    // Searchlight shadow map.
    ++pass_serial_;
    gfx_.Framebuffer(shadow_.fbo, shadow_.width, shadow_.height);
    glClearColor(1, 1, 1, 1);
    gfx_.SetDepth(true, true);
    gfx_.SetBlend(Blend::kNone);
    gfx_.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    DrawItems(packet.shadow, kShadowPass, packet);
    double t2 = NowMs();

    // Mirrored city for the wet ground.
    ++pass_serial_;
    gfx_.Framebuffer(reflect_.fbo, reflect_.width, reflect_.height);
    gfx_.SetDepth(true, true);
    gfx_.Clear(GL_DEPTH_BUFFER_BIT);
    DrawSky(packet, kReflectPass);
    gfx_.SetDepth(true, true);
    DrawItems(packet.reflect, kReflectPass, packet);
    double t3 = NowMs();

    // Main scene into the RGBA8 scene target at quarter scale (HDR up to 4), alpha carrying log depth.
    ++pass_serial_;
    gfx_.Framebuffer(scene_.fbo, scene_.width, scene_.height);
    gfx_.SetDepth(true, true);
    gfx_.Clear(GL_DEPTH_BUFFER_BIT);
    DrawSky(packet, kMainPass);
    gfx_.SetDepth(true, true);
    DrawItems(packet.opaque, kMainPass, packet);
    DrawTransparents(packet);
    double t4 = NowMs();

    Post(packet);
    gfx_.SetDepth(false, false);
    double t5 = NowMs();
    counters = gfx_.c;
    pass_ms[kPassUpload] = (float)(t1 - t0);
    pass_ms[kPassShadow] = (float)(t2 - t1);
    pass_ms[kPassReflect] = (float)(t3 - t2);
    pass_ms[kPassMain] = (float)(t4 - t3);
    pass_ms[kPassPost] = (float)(t5 - t4);
}

}  // namespace bench
