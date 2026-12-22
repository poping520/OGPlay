#include "renderer.h"

#include <GLES2/gl2ext.h>
#include <stdio.h>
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

const char* const kTextureNames[kMatCount] = {"palette", "white", "glass", "deck", "hull", "green"};
// Emission colour per material and how much of it comes from the albedo.
const float kEmission[kMatCount][4] = {{16, 16, 16, 1}, {2.2f, 1.5f, 0.8f, 0}, {0, 0, 0, 0},
                                       {0, 0, 0, 0},    {7, 0.85f, 0.2f, 0},   {0, 0, 0, 0}};

}  // namespace

bool Renderer::Init(AAssetManager* assets, Pack* pack, World* world, std::string& error) {
    pack_ = pack;
    world_ = world;
    // A new context: earlier GL names are gone, so forget them without deleting.
    static_shadow_ready_ = false;
    layout_vbo_ = 0, layout_kind_ = -1;
    mech_ = pack->FindMesh("mech");
    gfx_.Invalidate();
    const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (!extensions || !strstr(extensions, "GL_OES_compressed_ETC1_RGB8_texture")) {
        error = "GL_OES_compressed_ETC1_RGB8_texture is required";
        return false;
    }
    const std::string air = kAtmosphere;
    const std::string lit = air + kLitFragment, sky = air + kSkyFragment, floor = air + kFloorFragment;
    const std::string sprite = air + kSpriteFragment, shield = air + kShieldFragment;
    struct Spec {
        ProgramId id;
        const char* defines;
        const char* vs;
        const char* fs;
    } specs[] = {
        {kLit, "", kLitVertex, lit.c_str()},
        {kLitTwoSided, "#define TWOSIDED\n", kLitVertex, lit.c_str()},
        {kLitSkinned, "#define SKINNED\n", kLitVertex, lit.c_str()},
        {kDepth, "", kDepthVertex, kDepthFragment},
        {kDepthSkinned, "#define SKINNED\n", kDepthVertex, kDepthFragment},
        {kSky, "", kSkyVertex, sky.c_str()},
        {kFloor, "", kFloorVertex, floor.c_str()},
        {kSprite, "", kSpriteVertex, sprite.c_str()},
        {kGlow, "", kGlowVertex, kGlowFragment},
        {kShield, "", kShieldVertex, shield.c_str()},
        {kDownsample, "", kQuadVertex, kDownsampleFragment},
        {kBlur, "", kQuadVertex, kBlurFragment},
        {kShaft, "", kQuadVertex, kShaftFragment},
        {kComposite, "", kQuadVertex, kCompositeFragment},
        {kPresent, "", kQuadVertex, kPresentFragment},
    };
    for (const Spec& spec : specs)
        if (!LinkProgram(programs_[spec.id], spec.defines, spec.vs, spec.fs, error)) return false;

    pack->Upload();
    auto texture = [&](Texture& out, const std::string& name, bool repeat) {
        if (out.levels.empty() && !LoadTexture(assets, name.c_str(), out, error)) return false;
        UploadTexture(out, repeat);
        return true;
    };
    for (int i = 0; i < kMatCount; ++i)
        if (!texture(albedo_[i], kTextureNames[i], i != kMatPalette) ||
            !texture(mask_[i], std::string(kTextureNames[i]) + "_mask", i != kMatPalette))
            return false;
    if (!texture(noise_, "noise", true) || !texture(planet_, "planet", false) ||
        !texture(cloud_light_, "cloud_light", false) || !texture(cloud_alpha_, "cloud_alpha", false))
        return false;

    for (Batch& batch : world->batches) {
        batch.vbo =
            MakeBuffer(GL_ARRAY_BUFFER, batch.vertices.size() * sizeof(Vertex), batch.vertices.data(), GL_STATIC_DRAW);
        batch.ibo = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, batch.indices.size() * 2, batch.indices.data(), GL_STATIC_DRAW);
    }
    const float screen[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    screen_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, sizeof(screen), screen, GL_STATIC_DRAW);
    std::vector<uint16_t> indices;
    for (int q = 0; q < kQuadCapacity; ++q) {
        uint16_t b = (uint16_t)(q * 4);
        indices.insert(indices.end(),
                       {b, (uint16_t)(b + 1), (uint16_t)(b + 2), b, (uint16_t)(b + 2), (uint16_t)(b + 3)});
    }
    quad_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, indices.size() * 2, indices.data(), GL_STATIC_DRAW);
    indices.clear();
    for (int k = 0; k < kBanners; ++k)
        for (int y = 0; y + 1 < kBannerH; ++y)
            for (int x = 0; x + 1 < kBannerW; ++x) {
                uint16_t a = (uint16_t)(k * kBannerW * kBannerH + y * kBannerW + x), b = (uint16_t)(a + kBannerW);
                indices.insert(indices.end(), {a, (uint16_t)(a + 1), b, b, (uint16_t)(a + 1), (uint16_t)(b + 1)});
            }
    banner_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, indices.size() * 2, indices.data(), GL_STATIC_DRAW);
    banner_indices_ = (int)indices.size();
    {
        std::vector<float> dome;
        indices.clear();
        const int slices = 64, stacks = 24;
        for (int i = 0; i <= stacks; ++i)
            for (int j = 0; j <= slices; ++j) {
                float phi = (float)i / stacks * kPi * 0.55f, theta = (float)j / slices * kTau;
                dome.insert(dome.end(), {sinf(phi) * cosf(theta), cosf(phi), sinf(phi) * sinf(theta)});
            }
        for (int i = 0; i < stacks; ++i)
            for (int j = 0; j < slices; ++j) {
                uint16_t a = (uint16_t)(i * (slices + 1) + j), b = (uint16_t)(a + slices + 1);
                indices.insert(indices.end(), {a, b, (uint16_t)(a + 1), (uint16_t)(a + 1), b, (uint16_t)(b + 1)});
            }
        dome_vbo_ = MakeBuffer(GL_ARRAY_BUFFER, dome.size() * 4, dome.data(), GL_STATIC_DRAW);
        dome_ibo_ = MakeBuffer(GL_ELEMENT_ARRAY_BUFFER, indices.size() * 2, indices.data(), GL_STATIC_DRAW);
        dome_indices_ = (int)indices.size();
    }
    for (GLuint* buffer : {&mech_vbo_, &banner_vbo_, &sprite_vbo_, &glow_vbo_})
        *buffer = MakeBuffer(GL_ARRAY_BUFFER, 64, nullptr, GL_STREAM_DRAW);

    bool deep = strstr(extensions, "GL_OES_depth24") != nullptr;
    const GLenum depth = deep ? GL_DEPTH_COMPONENT24_OES : GL_DEPTH_COMPONENT16;
    bool ok = CreateTarget(scene_, kRenderW, kRenderH, depth, true);
    ok &= CreateTarget(static_shadow_, kStaticShadow, kStaticShadow, depth, false);
    ok &= CreateTarget(dynamic_shadow_, kDynamicShadow, kDynamicShadow, depth, false);
    ok &= CreateTarget(ldr_, kRenderW, kRenderH, 0, true);
    for (int i = 0; i < 2; ++i) {
        ok &= CreateTarget(half_[i], kRenderW / 2, kRenderH / 2, 0, true);
        ok &= CreateTarget(shaft_[i], kRenderW / 4, kRenderH / 4, 0, true);
        ok &= CreateTarget(quarter_[i], kRenderW / 4, kRenderH / 4, 0, true);
        ok &= CreateTarget(eighth_[i], kRenderW / 8, kRenderH / 8, 0, true);
        ok &= CreateTarget(sixteenth_[i], kRenderW / 16, kRenderH / 16, 0, true);
    }
    GLenum status = glGetError();
    if (!ok || status != GL_NO_ERROR) {
        char message[64];
        snprintf(message, sizeof(message), "GL setup failed: 0x%04x", status);
        error = message;
        return false;
    }
    gfx_.Invalidate();
    return true;
}

void Renderer::Resize(int width, int height) {
    width_ = width, height_ = height;
}

void Renderer::BindLayout(GLuint vbo, int stride, size_t offset, bool skinned, bool positions_only) {
    int kind = (skinned ? 1 : 0) | (positions_only ? 2 : 0);
    gfx_.BindArray(vbo);
    if (layout_vbo_ == vbo && layout_kind_ == kind && layout_offset_ == offset) return;
    layout_vbo_ = vbo, layout_kind_ = kind, layout_offset_ = offset;
    uint32_t mask = 1u << kPos;
    if (!positions_only) mask |= (1u << kNormal) | (1u << kUv) | (1u << kColor);
    if (skinned) mask |= (1u << kBones) | (1u << kWeights);
    gfx_.EnableAttribs(mask);
    gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, stride, offset);
    if (!positions_only) {
        gfx_.Pointer(kNormal, 4, GL_BYTE, GL_TRUE, stride, offset + 12);
        gfx_.Pointer(kUv, 2, GL_FLOAT, GL_FALSE, stride, offset + 16);
        gfx_.Pointer(kColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, offset + 24);
    }
    if (skinned) {
        gfx_.Pointer(kBones, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, offset + 28);
        gfx_.Pointer(kWeights, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, offset + 32);
    }
}

void Renderer::SetAtmosphere(const Program& p, const Packet& packet) {
    const Look& l = packet.look;
    const CameraState& cam = packet.cam;
    gfx_.UMat4(p, uViewProj, cam.viewproj.m);
    gfx_.U3f(p, uEye, cam.eye.x, cam.eye.y, cam.eye.z);
    gfx_.U3f(p, uSunDir, l.sun.x, l.sun.y, l.sun.z);
    Vec3 sun = l.sun_color * (l.sun_power / kPi);
    gfx_.U3f(p, uSunColor, sun.x, sun.y, sun.z);
    gfx_.U3f(p, uCool, l.cool.x, l.cool.y, l.cool.z);
    gfx_.U4f(p, uWarm, l.warm.x, l.warm.y, l.warm.z, l.glow);
    gfx_.U3f(p, uZenith, l.zenith.x, l.zenith.y, l.zenith.z);
    gfx_.U4f(p, uFog, l.density, l.height_fog, 1 / l.height_scale, l.ambient);
    gfx_.U4f(p, uEncode, 1 / cam.near_z, 1 / logf(cam.far_z / cam.near_z), packet.time, 0);
}

void Renderer::SetMaterial(const Program& p, int material) {
    gfx_.BindTexture(0, albedo_[material].id);
    gfx_.BindTexture(1, mask_[material].id);
    gfx_.U4fv(p, uEmit, 1, kEmission[material]);
}

void Renderer::DrawItems(const std::vector<DrawItem>& items, const Mat4& viewproj, bool depth_only,
                         const Packet& packet) {
    const Program* bound = nullptr;
    int material = -1;
    for (const DrawItem& item : items) {
        const bool skinned = item.kind == kItemSkinned;
        const Program& p = programs_[depth_only ? (skinned ? kDepthSkinned : kDepth)
                                                : (skinned                     ? kLitSkinned
                                                   : item.kind == kItemBanners ? kLitTwoSided
                                                                               : kLit)];
        if (bound != &p) {
            bound = &p, material = -1;
            gfx_.UseProgram(p);
            if (depth_only) {
                gfx_.UMat4(p, uViewProj, viewproj.m);
            } else {
                SetAtmosphere(p, packet);
                gfx_.UMat4(p, uShadowMat, packet.static_shadow.m);
                gfx_.UMat4(p, uShadowMat2, packet.dynamic_shadow.m);
                gfx_.BindTexture(3, static_shadow_.color);
                gfx_.BindTexture(4, dynamic_shadow_.color);
                const float* s = packet.ship_shade;
                gfx_.U4f(p, uShipShade, s[0], s[1], 1 / fmaxf(s[2], 1), 1 / fmaxf(s[3], 1));
                gfx_.U1f(p, uShipDusk, packet.ship_shade_strength);
                float pos[8], color[6];
                for (int i = 0; i < 2; ++i) {
                    const PointLight& light = packet.lights[i];
                    pos[i * 4] = light.pos.x, pos[i * 4 + 1] = light.pos.y, pos[i * 4 + 2] = light.pos.z;
                    pos[i * 4 + 3] = 1 / light.radius;
                    color[i * 3] = light.color.x, color[i * 3 + 1] = light.color.y, color[i * 3 + 2] = light.color.z;
                }
                gfx_.U4fv(p, uLightPos, 2, pos);
                gfx_.U3fv(p, uLightColor, 2, color);
            }
        }
        if (!depth_only) {
            if (material != item.material) SetMaterial(p, material = item.material);
            gfx_.U4fv(p, uTint, 1, item.tint);
            // The normal offset follows the texel size of the static map.
            float texel = 2 / (kStaticShadow * sqrtf(packet.static_shadow.m[0] * packet.static_shadow.m[0] +
                                                     packet.static_shadow.m[4] * packet.static_shadow.m[4] +
                                                     packet.static_shadow.m[8] * packet.static_shadow.m[8]));
            gfx_.U4f(p, uParams, item.params[0], item.params[1], 1.0f / kStaticShadow, texel * 1.6f);
        }
        gfx_.UMat4(p, uModel, item.model.m);
        gfx_.SetCull(item.kind != kItemBanners);
        switch (item.kind) {
        case kItemBatch: {
            const Batch& batch = world_->batches[(size_t)item.batch];
            BindLayout(batch.vbo, sizeof(Vertex), 0, false, depth_only);
            gfx_.BindElements(batch.ibo);
            gfx_.DrawElements(GL_TRIANGLES, (int)batch.indices.size(), 0);
            break;
        }
        case kItemMech:
            BindLayout(mech_vbo_, sizeof(Vertex), (size_t)item.batch * mech_->vertex_count * sizeof(Vertex), false,
                       depth_only);
            gfx_.BindElements(mech_->ibo);
            gfx_.DrawElements(GL_TRIANGLES, (int)mech_->index_count, 0);
            break;
        case kItemBanners:
            BindLayout(banner_vbo_, sizeof(Vertex), 0, false, depth_only);
            gfx_.BindElements(banner_ibo_);
            gfx_.DrawElements(GL_TRIANGLES, banner_indices_, 0);
            break;
        default: {
            if (skinned) gfx_.U4fv(p, uBones, 63, &packet.bones[(size_t)item.bones]);
            const Submesh& sub = item.mesh->submeshes[item.submesh];
            int stride = item.mesh->Stride();
            BindLayout(item.mesh->vbo, stride, sub.base * (size_t)stride, skinned, depth_only);
            gfx_.BindElements(item.mesh->ibo);
            gfx_.DrawElements(GL_TRIANGLES, (int)sub.count, sub.first * 2);
            break;
        }
        }
    }
}

void Renderer::DrawShadows(const Packet& packet) {
    gfx_.SetBlend(Blend::kNone);
    gfx_.SetDepth(true, true);
    glClearColor(1, 1, 1, 1);
    if (packet.static_shadow_dirty || !static_shadow_ready_) {
        gfx_.Framebuffer(static_shadow_.fbo, kStaticShadow, kStaticShadow);
        gfx_.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        DrawItems(packet.static_casters, packet.static_shadow, true, packet);
        static_shadow_ready_ = packet.static_shadow_dirty;
    }
    gfx_.Framebuffer(dynamic_shadow_.fbo, kDynamicShadow, kDynamicShadow);
    gfx_.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    DrawItems(packet.dynamic_casters, packet.dynamic_shadow, true, packet);
}

void Renderer::DrawSky(const Packet& packet) {
    gfx_.SetCull(false);
    gfx_.BindArray(screen_vbo_);
    layout_kind_ = -1;
    gfx_.EnableAttribs(1u << kPos);
    gfx_.Pointer(kPos, 2, GL_FLOAT, GL_FALSE, 8, 0);
    const Mat4& v = packet.cam.view;
    // Cloud floor first; the sky fills what is left.
    {
        const Program& p = programs_[kFloor];
        gfx_.UseProgram(p);
        SetAtmosphere(p, packet);
        gfx_.BindTexture(0, noise_.id);
        gfx_.U4f(p, uParams, packet.cam.eye.x, packet.cam.eye.z, -110, 80000);
        Vec3 lit = packet.look.cloud_lit * 0.62f, shade = Lerp(packet.look.cloud_shade, packet.look.cloud_lit, 0.25f);
        gfx_.U4f(p, uTint, lit.x, lit.y, lit.z, 1);
        gfx_.U4f(p, uEmit, shade.x, shade.y, shade.z, 1);
        gfx_.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    const Program& p = programs_[kSky];
    gfx_.UseProgram(p);
    SetAtmosphere(p, packet);
    float tx = 1 / packet.cam.proj.m[0], ty = 1 / packet.cam.proj.m[5];
    float corner[12] = {v.m[0] * tx, v.m[4] * tx, v.m[8] * tx, 0,       v.m[1] * ty, v.m[5] * ty,
                        v.m[9] * ty, 0,           -v.m[2],     -v.m[6], -v.m[10],    0};
    gfx_.U4fv(p, uCorner, 3, corner);
    // The planet stands over the western horizon; the texture spans 2 tan(7.5 deg) / 0.44 across.
    Vec3 dir = Normalize(V3(-0.367f, 0.334f, -0.868f)), right = Normalize(Cross(dir, V3(0, 1, 0))),
         up = Cross(right, dir);
    const float k = 0.44f / (2 * 0.1317f);
    float planet[12] = {dir.x,       dir.y, dir.z,    0,        right.x * k, right.y * k,
                        right.z * k, 0,     up.x * k, up.y * k, up.z * k,    0};
    gfx_.U4fv(p, uPlanet, 3, planet);
    gfx_.BindTexture(0, noise_.id);
    gfx_.BindTexture(1, planet_.id);
    glDepthFunc(GL_LEQUAL);
    gfx_.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDepthFunc(GL_LESS);
}

void Renderer::DrawBlended(const Packet& packet) {
    gfx_.SetDepth(true, false);
    layout_kind_ = -1;
    const int sprites = (int)packet.sprites.size() / 4, glows = (int)packet.glows.size() / 4;
    if (sprites) {
        const Program& p = programs_[kSprite];
        gfx_.UseProgram(p);
        SetAtmosphere(p, packet);
        gfx_.SetBlend(Blend::kAlphaKeepAlpha);
        gfx_.BindTexture(0, cloud_light_.id);
        gfx_.BindTexture(1, cloud_alpha_.id);
        gfx_.BindArray(sprite_vbo_);
        gfx_.EnableAttribs((1u << kPos) | (1u << kUv) | (1u << kColor) | (1u << kExtra));
        gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, sizeof(SpriteVertex), 0);
        gfx_.Pointer(kUv, 2, GL_FLOAT, GL_FALSE, sizeof(SpriteVertex), 12);
        gfx_.Pointer(kColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SpriteVertex), 20);
        gfx_.Pointer(kExtra, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SpriteVertex), 24);
        gfx_.BindElements(quad_ibo_);
        gfx_.DrawElements(GL_TRIANGLES, sprites * 6, 0);
    }
    gfx_.SetBlend(Blend::kAddKeepAlpha);
    if (packet.shield_level > 0.01f) {
        const Program& p = programs_[kShield];
        gfx_.UseProgram(p);
        SetAtmosphere(p, packet);
        gfx_.U4fv(p, uParams, 1, packet.shield);
        gfx_.U4f(p, uTint, packet.shield_hit.x, packet.shield_hit.y, packet.shield_hit.z, packet.shield_level);
        gfx_.U4f(p, uEmit, 0.55f, 2.2f, 3.6f, 1);
        gfx_.BindArray(dome_vbo_);
        gfx_.EnableAttribs(1u << kPos);
        gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, 12, 0);
        gfx_.BindElements(dome_ibo_);
        gfx_.DrawElements(GL_TRIANGLES, dome_indices_, 0);
    }
    if (glows) {
        const Program& p = programs_[kGlow];
        gfx_.UseProgram(p);
        gfx_.UMat4(p, uViewProj, packet.cam.viewproj.m);
        gfx_.BindArray(glow_vbo_);
        gfx_.EnableAttribs((1u << kPos) | (1u << kUv) | (1u << kColor));
        gfx_.Pointer(kPos, 3, GL_FLOAT, GL_FALSE, sizeof(GlowVertex), 0);
        gfx_.Pointer(kUv, 2, GL_FLOAT, GL_FALSE, sizeof(GlowVertex), 12);
        gfx_.Pointer(kColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlowVertex), 20);
        gfx_.BindElements(quad_ibo_);
        gfx_.DrawElements(GL_TRIANGLES, (glows < kQuadCapacity ? glows : kQuadCapacity) * 6, 0);
    }
    gfx_.SetBlend(Blend::kNone);
}

void Renderer::FullScreen() {
    gfx_.BindArray(screen_vbo_);
    gfx_.EnableAttribs(1u << kPos);
    gfx_.Pointer(kPos, 2, GL_FLOAT, GL_FALSE, 8, 0);
    gfx_.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Renderer::Filter(const Target& from, const Target& to, ProgramId program, float sx, float sy) {
    const Program& p = programs_[program];
    gfx_.Framebuffer(to.fbo, to.width, to.height);
    gfx_.UseProgram(p);
    gfx_.BindTexture(0, from.color);
    gfx_.U4f(p, uScreen, sx / from.width, sy / from.height, 0, 0);
    FullScreen();
}

void Renderer::Post(const Packet& packet) {
    const float* post = packet.post;
    gfx_.SetDepth(false, false);
    gfx_.SetCull(false);
    gfx_.SetBlend(Blend::kNone);
    layout_kind_ = -1;
    const Program& down = programs_[kDownsample];
    gfx_.UseProgram(down);
    gfx_.U4f(down, uParams, post[kExposure], post[kBloomThreshold], 0, 0);
    Filter(scene_, half_[0], kDownsample, 0.5f, 0.5f);
    gfx_.U4f(down, uParams, 1, 0, 0, 0);
    Filter(half_[0], quarter_[0], kDownsample, 0.5f, 0.5f);
    Filter(quarter_[0], eighth_[0], kDownsample, 0.5f, 0.5f);
    Filter(eighth_[0], sixteenth_[0], kDownsample, 0.5f, 0.5f);

    // Shafts start from the bright parts before the blurs overwrite the quarter target.
    Vec4 sun = Transform4(packet.cam.viewproj, packet.cam.eye + packet.look.sun * 10000);
    float strength = sun.w > 0 ? post[kShafts] : 0;
    float x = sun.w > 0 ? sun.x / sun.w * 0.5f + 0.5f : 0.5f, y = sun.w > 0 ? sun.y / sun.w * 0.5f + 0.5f : 0.5f;
    strength *= Saturate(1.8f - fmaxf(fabsf(x - 0.5f), fabsf(y - 0.5f)) * 1.6f);
    const Program& shaft = programs_[kShaft];
    gfx_.UseProgram(shaft);
    gfx_.U4f(shaft, uParams, x, y, strength, 0);
    Filter(quarter_[0], shaft_[0], kShaft, 1, 1);
    Filter(shaft_[0], shaft_[1], kBlur, 1, 0);
    Filter(shaft_[1], shaft_[0], kBlur, 0, 1);

    Target* levels[3] = {quarter_, eighth_, sixteenth_};
    for (Target* level : levels) {
        Filter(level[0], level[1], kBlur, 1, 0);
        Filter(level[1], level[0], kBlur, 0, 1);
    }
    Filter(sixteenth_[0], sixteenth_[1], kBlur, 2.5f, 0);
    Filter(sixteenth_[1], sixteenth_[0], kBlur, 0, 2.5f);

    const Program& p = programs_[kComposite];
    gfx_.UseProgram(p);
    gfx_.Framebuffer(ldr_.fbo, kRenderW, kRenderH);
    gfx_.BindTexture(0, scene_.color);
    gfx_.BindTexture(1, quarter_[0].color);
    gfx_.BindTexture(2, eighth_[0].color);
    gfx_.BindTexture(3, shaft_[0].color);
    gfx_.BindTexture(4, sixteenth_[0].color);
    const CameraState& cam = packet.cam;
    Mat4 reproject = Mul(packet.prev_viewproj, Inverse(cam.viewproj));
    gfx_.UMat4(p, uReproject, reproject.m);
    gfx_.U4f(p, uEncode, cam.near_z, logf(cam.far_z / cam.near_z), packet.time, 0);
    gfx_.U4f(p, uParams, cam.proj.m[10], cam.proj.m[14], 0, 0);
    gfx_.U4f(p, uPost0, post[kExposure], post[kBloom], post[kMotionBlur], post[kSaturation]);
    gfx_.U4f(p, uPost1, post[kContrast], post[kVignette], post[kGrain], post[kFade]);
    gfx_.U4f(p, uPost2, 3.2f, 2.9f, 2.5f, post[kFlash]);
    FullScreen();

    const Program& present = programs_[kPresent];
    gfx_.UseProgram(present);
    gfx_.Framebuffer(0, width_, height_);
    gfx_.BindTexture(0, ldr_.color);
    gfx_.U4f(present, uScreen, 1.0f / kRenderW, 1.0f / kRenderH, 0, 0);
    FullScreen();
}

void Renderer::Render(const Packet& packet) {
    gfx_.Invalidate();  // The Java HUD changed GL state after the previous frame.
    layout_kind_ = -1;
    gfx_.c = {};
    double t0 = NowMs();
    auto stream = [&](GLuint buffer, const void* data, size_t size) {
        gfx_.BindArray(buffer);
        gfx_.BufferData(GL_ARRAY_BUFFER, size, data, GL_STREAM_DRAW);
    };
    stream(mech_vbo_, packet.mech_vertices.data(), packet.mech_vertices.size() * sizeof(Vertex));
    stream(banner_vbo_, packet.banner_vertices.data(), packet.banner_vertices.size() * sizeof(Vertex));
    stream(sprite_vbo_, packet.sprites.data(), packet.sprites.size() * sizeof(SpriteVertex));
    stream(glow_vbo_, packet.glows.data(), packet.glows.size() * sizeof(GlowVertex));
    double t1 = NowMs();
    DrawShadows(packet);
    double t2 = NowMs();
    gfx_.Framebuffer(scene_.fbo, kRenderW, kRenderH);
    gfx_.SetDepth(true, true);
    gfx_.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    DrawItems(packet.opaque, packet.cam.viewproj, false, packet);
    DrawSky(packet);
    double t3 = NowMs();
    DrawBlended(packet);
    double t4 = NowMs();
    Post(packet);
    double t5 = NowMs();
    counters = gfx_.c;
    pass_ms[kPassUpload] = (float)(t1 - t0);
    pass_ms[kPassShadow] = (float)(t2 - t1);
    pass_ms[kPassScene] = (float)(t3 - t2);
    pass_ms[kPassBlend] = (float)(t4 - t3);
    pass_ms[kPassPost] = (float)(t5 - t4);
}

}  // namespace bench
