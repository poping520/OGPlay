// GLES 2.0 access with a state cache and per-frame call counters, as engines of the era had.
#pragma once

#include <GLES2/gl2.h>
#include <stdint.h>

#include <string>

namespace bench {

struct Counters {
    uint32_t gl_calls, draws, triangles, upload_bytes, program_binds, texture_binds, buffer_binds;
};

enum Attrib { kPos = 0, kNormal = 1, kUv = 2, kColor = 3, kBones = 4, kWeights = 5, kExtra = 6 };

enum Uniform {
    uViewProj,
    uModel,
    uEye,
    uSunDir,
    uSunColor,
    uCool,
    uWarm,
    uZenith,
    uFog,
    uEncode,
    uTint,
    uParams,
    uEmit,
    uShipShade,
    uShipDusk,
    uLightPos,
    uLightColor,
    uTex,
    uTex2,
    uTex3,
    uShadow,
    uShadow2,
    uShadowMat,
    uShadowMat2,
    uBones,
    uCorner,
    uPlanet,
    uScreen,
    uReproject,
    uPost0,
    uPost1,
    uPost2,
    uUniformCount
};

struct Program {
    GLuint id = 0;
    GLint u[uUniformCount];
};

enum class Blend { kNone, kAddKeepAlpha, kAlphaKeepAlpha };

class Gfx {
public:
    Counters c = {};

    void Invalidate();  // After foreign GL code (the Java HUD) or a new context.
    void UseProgram(const Program& p);
    void BindArray(GLuint buffer);
    void BindElements(GLuint buffer);
    void BindTexture(int unit, GLuint texture);
    void EnableAttribs(uint32_t mask);
    void Pointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, size_t offset);
    void SetBlend(Blend mode);
    void SetDepth(bool test, bool write);
    void SetCull(bool cull);
    void Framebuffer(GLuint fbo, int width, int height);

    void U1i(const Program& p, Uniform u, int v);
    void U1f(const Program& p, Uniform u, float v);
    void U3f(const Program& p, Uniform u, float x, float y, float z);
    void U3fv(const Program& p, Uniform u, int count, const float* v);
    void U4f(const Program& p, Uniform u, float x, float y, float z, float w);
    void U4fv(const Program& p, Uniform u, int count, const float* v);
    void UMat4(const Program& p, Uniform u, const float* m);

    void DrawElements(GLenum mode, int count, size_t offset);
    void DrawArrays(GLenum mode, int first, int count);
    void BufferData(GLenum target, size_t size, const void* data, GLenum usage);
    void BufferSubData(GLenum target, size_t offset, size_t size, const void* data);
    void Clear(GLbitfield mask);

private:
    GLuint program_ = ~0u, array_ = ~0u, elements_ = ~0u, fbo_ = ~0u;
    GLuint textures_[8];
    int active_unit_ = -1;
    uint32_t attribs_ = 0;
    int blend_ = -1, depth_test_ = -1, depth_write_ = -1, cull_ = -1;
};

bool LinkProgram(Program& program, const char* defines, const char* vertex, const char* fragment, std::string& error);

// Render target with a colour texture and an optional depth renderbuffer.
struct Target {
    GLuint fbo = 0, color = 0, depth = 0;
    int width = 0, height = 0;
};

// depth_format is 0 for no depth buffer.
bool CreateTarget(Target& target, int width, int height, GLenum depth_format, bool linear);
void DestroyTarget(Target& target);

}  // namespace bench
