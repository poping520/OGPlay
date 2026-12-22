#include "gfx.h"

#include <string.h>

namespace bench {

static const char* const kUniformNames[uUniformCount] = {
    "u_viewproj",   "u_model",  "u_eye",    "u_sundir", "u_suncolor",  "u_cool",      "u_warm",      "u_zenith",
    "u_fog",        "u_encode", "u_tint",   "u_params", "u_emit",      "u_shipshade", "u_shipdusk",  "u_lightpos",
    "u_lightcolor", "u_tex",    "u_tex2",   "u_tex3",   "u_shadow",    "u_shadow2",   "u_shadowmat", "u_shadowmat2",
    "u_bones",      "u_corner", "u_planet", "u_screen", "u_reproject", "u_post0",     "u_post1",     "u_post2",
};

void Gfx::Invalidate() {
    program_ = array_ = elements_ = fbo_ = ~0u;
    for (GLuint& t : textures_)
        t = ~0u;
    active_unit_ = -1;
    blend_ = depth_test_ = depth_write_ = cull_ = -1;
    // Attribute arrays left enabled by other code would read stale pointers; start from all off.
    for (int i = 0; i < 8; ++i)
        glDisableVertexAttribArray(i);
    attribs_ = 0;
}

void Gfx::UseProgram(const Program& p) {
    if (program_ == p.id) return;
    program_ = p.id;
    ++c.gl_calls, ++c.program_binds;
    glUseProgram(p.id);
}

void Gfx::BindArray(GLuint buffer) {
    if (array_ == buffer) return;
    array_ = buffer;
    ++c.gl_calls, ++c.buffer_binds;
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
}

void Gfx::BindElements(GLuint buffer) {
    if (elements_ == buffer) return;
    elements_ = buffer;
    ++c.gl_calls, ++c.buffer_binds;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
}

void Gfx::BindTexture(int unit, GLuint texture) {
    if (textures_[unit] == texture) return;
    if (active_unit_ != unit) {
        active_unit_ = unit;
        ++c.gl_calls;
        glActiveTexture(GL_TEXTURE0 + unit);
    }
    textures_[unit] = texture;
    ++c.gl_calls, ++c.texture_binds;
    glBindTexture(GL_TEXTURE_2D, texture);
}

void Gfx::EnableAttribs(uint32_t mask) {
    uint32_t change = mask ^ attribs_;
    for (int i = 0; change; ++i, change >>= 1) {
        if (!(change & 1)) continue;
        ++c.gl_calls;
        if (mask & (1u << i))
            glEnableVertexAttribArray(i);
        else
            glDisableVertexAttribArray(i);
    }
    attribs_ = mask;
}

void Gfx::Pointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, size_t offset) {
    ++c.gl_calls;
    glVertexAttribPointer(index, size, type, normalized, stride, reinterpret_cast<const void*>(offset));
}

void Gfx::SetBlend(Blend mode) {
    if (blend_ == (int)mode) return;
    bool was_on = blend_ > 0;
    blend_ = (int)mode;
    if (mode == Blend::kNone) {
        ++c.gl_calls;
        glDisable(GL_BLEND);
        return;
    }
    if (!was_on) ++c.gl_calls, glEnable(GL_BLEND);
    ++c.gl_calls;
    switch (mode) {
    // Transparent passes keep the encoded depth in the scene target's alpha channel.
    case Blend::kAddKeepAlpha: glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE); break;
    case Blend::kAlphaKeepAlpha: glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE); break;
    default: break;
    }
}

void Gfx::SetDepth(bool test, bool write) {
    if (depth_test_ != (int)test) {
        depth_test_ = test;
        ++c.gl_calls;
        test ? glEnable(GL_DEPTH_TEST) : glDisable(GL_DEPTH_TEST);
    }
    if (depth_write_ != (int)write) {
        depth_write_ = write;
        ++c.gl_calls;
        glDepthMask(write ? GL_TRUE : GL_FALSE);
    }
}

void Gfx::SetCull(bool cull) {
    if (cull_ == (int)cull) return;
    cull_ = cull;
    ++c.gl_calls;
    cull ? glEnable(GL_CULL_FACE) : glDisable(GL_CULL_FACE);
}

void Gfx::Framebuffer(GLuint fbo, int width, int height) {
    if (fbo_ != fbo) {
        fbo_ = fbo;
        ++c.gl_calls;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    }
    ++c.gl_calls;
    glViewport(0, 0, width, height);
}

void Gfx::U1i(const Program& p, Uniform u, int v) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniform1i(p.u[u], v);
}

void Gfx::U1f(const Program& p, Uniform u, float v) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniform1f(p.u[u], v);
}

void Gfx::U3f(const Program& p, Uniform u, float x, float y, float z) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniform3f(p.u[u], x, y, z);
}

void Gfx::U3fv(const Program& p, Uniform u, int count, const float* v) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniform3fv(p.u[u], count, v);
}

void Gfx::U4f(const Program& p, Uniform u, float x, float y, float z, float w) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniform4f(p.u[u], x, y, z, w);
}

void Gfx::U4fv(const Program& p, Uniform u, int count, const float* v) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniform4fv(p.u[u], count, v);
}

void Gfx::UMat4(const Program& p, Uniform u, const float* m) {
    if (p.u[u] < 0) return;
    ++c.gl_calls;
    glUniformMatrix4fv(p.u[u], 1, GL_FALSE, m);
}

void Gfx::DrawElements(GLenum mode, int count, size_t offset) {
    ++c.gl_calls, ++c.draws;
    c.triangles += mode == GL_TRIANGLES ? count / 3 : 0;
    glDrawElements(mode, count, GL_UNSIGNED_SHORT, reinterpret_cast<const void*>(offset));
}

void Gfx::DrawArrays(GLenum mode, int first, int count) {
    ++c.gl_calls, ++c.draws;
    c.triangles += mode == GL_TRIANGLES ? count / 3 : (mode == GL_TRIANGLE_STRIP ? count - 2 : 0);
    glDrawArrays(mode, first, count);
}

void Gfx::BufferData(GLenum target, size_t size, const void* data, GLenum usage) {
    ++c.gl_calls;
    c.upload_bytes += data ? (uint32_t)size : 0;
    glBufferData(target, (GLsizeiptr)size, data, usage);
}

void Gfx::BufferSubData(GLenum target, size_t offset, size_t size, const void* data) {
    if (!size) return;
    ++c.gl_calls;
    c.upload_bytes += (uint32_t)size;
    glBufferSubData(target, (GLintptr)offset, (GLsizeiptr)size, data);
}

void Gfx::Clear(GLbitfield mask) {
    ++c.gl_calls;
    glClear(mask);
}

static GLuint Compile(GLenum type, const char* defines, const char* source, std::string& error) {
    GLuint shader = glCreateShader(type);
    const char* sources[3] = {"precision highp float;\n", defines, source};
    if (type == GL_FRAGMENT_SHADER) {
        // World positions reach tens of kilometres, so fragment shaders need highp where the GPU has it.
        sources[0] =
            "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n";
    }
    glShaderSource(shader, 3, sources, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
        error = std::string(type == GL_VERTEX_SHADER ? "vertex " : "fragment ") + defines + ": " + log;
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool LinkProgram(Program& program, const char* defines, const char* vertex, const char* fragment, std::string& error) {
    GLuint vs = Compile(GL_VERTEX_SHADER, defines, vertex, error);
    if (!vs) return false;
    GLuint fs = Compile(GL_FRAGMENT_SHADER, defines, fragment, error);
    if (!fs) {
        glDeleteShader(vs);
        return false;
    }
    GLuint id = glCreateProgram();
    glAttachShader(id, vs);
    glAttachShader(id, fs);
    static const char* const kAttribs[] = {"a_pos", "a_normal", "a_uv", "a_color", "a_bones", "a_weights", "a_extra"};
    for (int i = 0; i < 7; ++i)
        glBindAttribLocation(id, i, kAttribs[i]);
    glLinkProgram(id);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetProgramInfoLog(id, sizeof(log) - 1, nullptr, log);
        error = std::string("link ") + defines + ": " + log;
        glDeleteProgram(id);
        return false;
    }
    program.id = id;
    glUseProgram(id);
    for (int i = 0; i < uUniformCount; ++i)
        program.u[i] = glGetUniformLocation(id, kUniformNames[i]);
    // Fixed sampler units.
    const Uniform samplers[] = {uTex, uTex2, uTex3, uShadow, uShadow2};
    for (int unit = 0; unit < 5; ++unit)
        if (program.u[samplers[unit]] >= 0) glUniform1i(program.u[samplers[unit]], unit);
    return true;
}

bool CreateTarget(Target& target, int width, int height, GLenum depth_format, bool linear) {
    target.width = width;
    target.height = height;
    glGenTextures(1, &target.color);
    glBindTexture(GL_TEXTURE_2D, target.color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &target.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.color, 0);
    if (depth_format) {
        glGenRenderbuffers(1, &target.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, target.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, depth_format, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, target.depth);
    }
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return ok;
}

void DestroyTarget(Target& target) {
    if (target.fbo) glDeleteFramebuffers(1, &target.fbo);
    if (target.color) glDeleteTextures(1, &target.color);
    if (target.depth) glDeleteRenderbuffers(1, &target.depth);
    target = Target();
}

}  // namespace bench
