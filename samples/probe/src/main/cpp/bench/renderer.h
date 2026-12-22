// GL-thread renderer: a static shadow map redrawn at each cut, a dynamic one per frame, the scene at a
// fixed resolution, sorted sprites and glows, and the post chain up to the scaled present.
#pragma once

#include <string>

#include "assets.h"
#include "gfx.h"
#include "scene.h"

namespace bench {

enum PassTime { kPassUpload, kPassShadow, kPassScene, kPassBlend, kPassPost, kPassCount };

class Renderer {
public:
    bool Init(AAssetManager* assets, Pack* pack, World* world, std::string& error);
    void Resize(int width, int height);
    void Render(const Packet& packet);
    Counters counters = {};
    float pass_ms[kPassCount] = {};

private:
    enum ProgramId {
        kLit,
        kLitTwoSided,
        kLitSkinned,
        kDepth,
        kDepthSkinned,
        kSky,
        kFloor,
        kSprite,
        kGlow,
        kShield,
        kDownsample,
        kBlur,
        kShaft,
        kComposite,
        kPresent,
        kProgramCount
    };

    void SetAtmosphere(const Program& p, const Packet& packet);
    void DrawItems(const std::vector<DrawItem>& items, const Mat4& viewproj, bool depth_only, const Packet& packet);
    void DrawShadows(const Packet& packet);
    void DrawSky(const Packet& packet);
    void DrawBlended(const Packet& packet);
    void BindLayout(GLuint vbo, int stride, size_t offset, bool skinned, bool positions_only);
    void FullScreen();
    void Filter(const Target& from, const Target& to, ProgramId program, float sx, float sy);
    void Post(const Packet& packet);
    void SetMaterial(const Program& p, int material);

    Gfx gfx_;
    Pack* pack_ = nullptr;
    World* world_ = nullptr;
    Program programs_[kProgramCount];
    Texture albedo_[kMatCount], mask_[kMatCount], noise_, planet_, cloud_light_, cloud_alpha_;
    GLuint screen_vbo_ = 0, quad_ibo_ = 0, dome_vbo_ = 0, dome_ibo_ = 0, banner_ibo_ = 0;
    GLuint mech_vbo_ = 0, banner_vbo_ = 0, sprite_vbo_ = 0, glow_vbo_ = 0;
    int dome_indices_ = 0, banner_indices_ = 0;
    const Mesh* mech_ = nullptr;
    GLuint layout_vbo_ = 0;
    size_t layout_offset_ = 0;
    int layout_kind_ = -1;
    bool static_shadow_ready_ = false;
    int width_ = 1, height_ = 1;
    Target scene_, static_shadow_, dynamic_shadow_, ldr_, shaft_[2], half_[2], quarter_[2], eighth_[2], sixteenth_[2];
};

}  // namespace bench
