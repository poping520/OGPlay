// GL-thread renderer: shadow, planar reflection and main passes, transparents, and the post chain.
#pragma once

#include <string>

#include "assets.h"
#include "gfx.h"
#include "scene.h"

namespace bench {

enum PassTime { kPassUpload, kPassShadow, kPassReflect, kPassMain, kPassPost, kPassCount };

class Renderer {
public:
    bool Init(AAssetManager* assets, Pack* pack, World* world, GLuint ads_texture, std::string& error);
    void Resize(int width, int height);
    void Render(const Packet& packet);
    Counters counters = {};
    float pass_ms[kPassCount] = {};

private:
    enum ProgramId {
        kPaletteMain,
        kPaletteReflect,
        kFacadeMain,
        kFacadeReflect,
        kSkinnedMain,
        kGround,
        kDepth,
        kDepthSkinned,
        kSky,
        kSkyReflect,
        kHolo,
        kCone,
        kParticleAdd,
        kParticleSmoke,
        kRain,
        kDownsample,
        kBlur,
        kCopy,
        kComposite,
        kProgramCount
    };

    enum PassKind { kShadowPass, kReflectPass, kMainPass };

    void SetGlobals(const Program& p, PassKind pass, const Packet& packet);
    void DrawItems(const std::vector<DrawItem>& items, PassKind pass, const Packet& packet);
    void DrawSky(const Packet& packet, PassKind pass);
    void DrawTransparents(const Packet& packet);
    void BindLayout(GLuint vbo, int stride, bool skinned, bool positions_only);
    void FullScreen(const Program& p);
    void Post(const Packet& packet);
    void Blit(const Target& from, const Target& to, ProgramId program, float threshold, bool blur_x, bool add);

    Gfx gfx_;
    Pack* pack_ = nullptr;
    World* world_ = nullptr;
    Program programs_[kProgramCount];
    int program_pass_[kProgramCount];
    int pass_serial_ = 0;
    Texture palette_, facades_[4], glows_[4], sky_, asphalt_, pavement_, wet_;
    GLuint ads_ = 0, video_ = 0, lut_ = 0;
    GLuint sky_vbo_ = 0, sky_ibo_ = 0, cone_vbo_ = 0, cone_ibo_ = 0, quad_vbo_ = 0, screen_vbo_ = 0, rain_vbo_ = 0;
    GLuint ground_vbo_ = 0, ground_ibo_ = 0, particle_ibo_ = 0, drone_ibo_ = 0;
    GLuint hero_vbo_ = 0, debris_vbo_ = 0, drone_vbo_ = 0, add_vbo_ = 0, alpha_vbo_ = 0, streak_vbo_ = 0;
    int sky_indices_ = 0, cone_indices_ = 0, drone_indices_per_ = 0, drone_vertices_per_ = 0;
    GLuint bound_layout_vbo_ = 0;
    int bound_layout_kind_ = -1;
    int width_ = 0, height_ = 0;
    Target scene_, reflect_, shadow_, half_[3], quarter_[2], eighth_[2], sixteenth_[2];
    const Mesh* crowd_ = nullptr;
    const Mesh* hero_ = nullptr;
    const Mesh* drone_ = nullptr;
};

}  // namespace bench
