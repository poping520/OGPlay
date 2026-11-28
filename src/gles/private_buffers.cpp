#include "ogplay/gles/private_buffers.h"

#include <limits>
#include <mutex>
#include <stdexcept>

#include "ogplay/gles/angle_frame.h"

#if OGPLAY_HAS_ANGLE
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#endif

namespace ogplay::gles {
namespace {
#if OGPLAY_HAS_ANGLE
struct Names final {
    std::mutex mutex;
    std::uint64_t next{kPrivateBufferNameBegin};
    std::vector<std::uint32_t> recycled;
};

Names& Pool() {
    static Names names;
    return names;
}

void CheckGl(const char* operation) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR) throw GlesApiError(operation, error);
}

void RequireCurrent() {
    if (eglGetCurrentContext() == EGL_NO_CONTEXT)
        throw std::logic_error("private buffer operation requires a current context");
}

GLenum BindingQuery(const std::uint32_t target) {
    switch (target) {
    case GL_ARRAY_BUFFER: return GL_ARRAY_BUFFER_BINDING;
    case GL_ELEMENT_ARRAY_BUFFER: return GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case 0x88EBU: return 0x88EDU;  // PIXEL_PACK_BUFFER
    default: throw GlesApiError("private buffer target", GL_INVALID_ENUM);
    }
}
#endif
}  // namespace

std::vector<std::uint32_t> GeneratePrivateBufferNames(const std::size_t count, const std::uint32_t target) {
#if OGPLAY_HAS_ANGLE
    RequireCurrent();
    if (count > static_cast<std::size_t>((std::numeric_limits<GLsizei>::max)()))
        throw std::length_error("private buffer count exceeds GLsizei");
    std::vector<std::uint32_t> result;
    result.reserve(count);
    GLint previous{};
    glGetIntegerv(BindingQuery(target), &previous);
    CheckGl("private buffer binding query");
    auto& pool = Pool();
    std::scoped_lock lock(pool.mutex);
    // Reserve rollback space before creating any GL objects.
    pool.recycled.reserve(pool.recycled.size() + count);
    try {
        while (result.size() < count) {
            std::uint32_t name{};
            if (!pool.recycled.empty()) {
                name = pool.recycled.back();
                pool.recycled.pop_back();
            } else {
                if (pool.next > (std::numeric_limits<std::uint32_t>::max)())
                    throw std::runtime_error("private buffer names exhausted");
                name = static_cast<std::uint32_t>(pool.next++);
            }
            const auto exists = glIsBuffer(name);
            CheckGl("private buffer existence query");
            if (exists == GL_TRUE) continue;
            glBindBuffer(target, name);
            CheckGl("private buffer creation");
            result.push_back(name);
        }
        glBindBuffer(target, static_cast<GLuint>(previous));
        CheckGl("private buffer binding restore");
    } catch (...) {
        for (const auto name : result) {
            glDeleteBuffers(1, &name);
            if (glGetError() == GL_NO_ERROR) pool.recycled.push_back(name);
        }
        glBindBuffer(target, static_cast<GLuint>(previous));
        static_cast<void>(glGetError());
        throw;
    }
    return result;
#else
    static_cast<void>(count);
    static_cast<void>(target);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void DeletePrivateBufferNames(const std::span<const std::uint32_t> names) {
#if OGPLAY_HAS_ANGLE
    RequireCurrent();
    for (const auto name : names)
        if (name != 0U && !IsPrivateBufferName(name))
            throw std::invalid_argument("buffer name is outside the private range");
    auto& pool = Pool();
    std::scoped_lock lock(pool.mutex);
    pool.recycled.reserve(pool.recycled.size() + names.size());
    for (const auto name : names) {
        if (name == 0U) continue;
        glDeleteBuffers(1, &name);
        CheckGl("private buffer deletion");
        pool.recycled.push_back(name);
    }
#else
    static_cast<void>(names);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}
}  // namespace ogplay::gles
