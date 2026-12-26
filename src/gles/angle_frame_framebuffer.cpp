#include "ogplay/gles/angle_frame.h"

#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if OGPLAY_HAS_ANGLE
#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif

namespace ogplay::gles {
namespace {

void ValidateCount(const std::size_t count, const char* resource) {
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error(std::string("ANGLE ") + resource +
                                " count overflows GLsizei");
    }
}

#if OGPLAY_HAS_ANGLE
// An empty resolve would overwrite the initialized Metal texture with undefined samples.
void ClearPackedMultisampleColor() {
    GLfloat color[4]{};
    GLboolean mask[4]{};
    glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    if (scissor) glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(color[0], color[1], color[2], color[3]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

bool HasExtensionToken(const char* const extensions, const std::string_view token) {
    if (extensions == nullptr) return false;
    const std::string_view list(extensions);
    for (std::size_t start = 0; start < list.size();) {
        const auto end = list.find(' ', start);
        if (list.substr(start, end - start) == token) return true;
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return false;
}
#endif

}  // namespace

AngleFrame::PresentationReadScope::PresentationReadScope(AngleFrame& frame)
    : converted_(frame.ConvertPresentationSource()) {}

AngleFrame::PresentationReadScope::~PresentationReadScope() {
#if OGPLAY_HAS_ANGLE
    // Conversion only runs while the read binding is the default surface.
    if (converted_) glBindFramebuffer(GL_READ_FRAMEBUFFER, 0U);
#endif
}

bool AngleFrame::ConvertPresentationSource() {
#if OGPLAY_HAS_ANGLE
    // Packed and multisampled defaults are private FBOs with their own read
    // path; RGBA8/RGB888 surfaces already read without a format conversion.
    if (color_format_ != EglColorFormat::rgb565 || private_default_ || multisample_framebuffer_ != 0U ||
        presentation_conversion_unavailable_ || width_ == 0U || height_ == 0U ||
        width_ > static_cast<std::uint32_t>(std::numeric_limits<GLint>::max()) ||
        height_ > static_cast<std::uint32_t>(std::numeric_limits<GLint>::max()))
        return false;
    const bool es3 = ClientVersion() >= 3;
    using Blit = void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    Blit blit{};
    if (es3) {
        blit = &glBlitFramebuffer;
    } else if (HasExtensionToken(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)), "GL_NV_framebuffer_blit") &&
               HasExtensionToken(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)), "GL_OES_rgb8_rgba8")) {
        blit = reinterpret_cast<Blit>(eglGetProcAddress("glBlitFramebufferNV"));
    }
    if (blit == nullptr) {
        presentation_conversion_unavailable_ = true;
        return false;
    }
    GLint read{}, draw{}, renderbuffer{};
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    if (read != 0) return false;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
    const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    const bool discard = es3 && glIsEnabled(GL_RASTERIZER_DISCARD) == GL_TRUE;
    const auto width = static_cast<GLint>(width_), height = static_cast<GLint>(height_);
    bool complete = true;
    if (presentation_framebuffer_ == 0U || presentation_width_ != width_ || presentation_height_ != height_) {
        if (presentation_framebuffer_ == 0U) glGenFramebuffers(1, &presentation_framebuffer_);
        GLuint storage{};
        glGenRenderbuffers(1, &storage);
        glBindRenderbuffer(GL_RENDERBUFFER, storage);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, presentation_framebuffer_);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, storage);
        complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        // Deleting a renderbuffer detaches it from a bound framebuffer.
        // Unbind first so the private attachment survives deletion of its name.
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw));
        glDeleteRenderbuffers(1, &storage);
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(renderbuffer));
        presentation_width_ = width_;
        presentation_height_ = height_;
    }
    if (complete) {
        if (scissor) glDisable(GL_SCISSOR_TEST);
        if (discard) glDisable(GL_RASTERIZER_DISCARD);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, presentation_framebuffer_);
        blit(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        if (scissor) glEnable(GL_SCISSOR_TEST);
        if (discard) glEnable(GL_RASTERIZER_DISCARD);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw));
    // A backend that rejects the conversion keeps the direct read for this context.
    if (!complete || glGetError() != GL_NO_ERROR) {
        presentation_conversion_unavailable_ = true;
        return false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, presentation_framebuffer_);
    return true;
#else
    return false;
#endif
}

void AngleFrame::BindPackedDefault(EglHandle draw_image, EglHandle read_image, EglHandle draw_depth, EglHandle read_depth) {
#if OGPLAY_HAS_ANGLE
    if (!draw_image || !read_image) throw GlesApiError("packed framebuffer image", GL_INVALID_OPERATION);
    GLint rb{}, old_draw{}, old_read{};
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read);
    auto bind = reinterpret_cast<void(*)(GLenum,void*)>(eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES"));
    if (!bind) throw GlesApiError("packed framebuffer import", GL_INVALID_OPERATION);
    std::array<GLuint,4> imported{};
    std::array<GLuint,2> framebuffers{};
    glGenRenderbuffers(4, imported.data());
    glGenFramebuffers(2, framebuffers.data());
    const auto clean_imports = [&] {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(rb));
        glDeleteRenderbuffers(4, imported.data());
    };
    try {
        RequireNoError("packed framebuffer allocation");
        for (std::size_t i = 0; i < 2; ++i) {
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[i]);
            glBindRenderbuffer(GL_RENDERBUFFER, imported[i]);
            bind(GL_RENDERBUFFER, reinterpret_cast<void*>(i ? read_image : draw_image));
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, imported[i]);
            const auto depth_image=i ? read_depth : draw_depth;
            if (depth_image) {
                glBindRenderbuffer(GL_RENDERBUFFER, imported[i+2]);
                bind(GL_RENDERBUFFER,reinterpret_cast<void*>(depth_image));
                glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,imported[i+2]);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_STENCIL_ATTACHMENT,GL_RENDERBUFFER,imported[i+2]);
            }
            RequireNoError("packed framebuffer import");
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                throw GlesApiError("packed framebuffer completeness", GL_INVALID_FRAMEBUFFER_OPERATION);
        }
        // Attachments retain the storage. Delete import names while neither
        // private FBO is bound; guest renderbuffer names cannot collide.
        clean_imports();
        RequireNoError("packed framebuffer cleanup");
    } catch (...) {
        clean_imports();
        glDeleteFramebuffers(2, framebuffers.data());
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(old_draw));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(old_read));
        throw;
    }
    glDeleteFramebuffers(2, packed_framebuffers_.data());
    packed_framebuffers_ = framebuffers;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, ResolveFramebuffer(GL_DRAW_FRAMEBUFFER, guest_framebuffer_bindings_[0], false));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, ResolveFramebuffer(GL_READ_FRAMEBUFFER, guest_framebuffer_bindings_[1], false));
    RequireNoError("packed framebuffer bind");
#else
    static_cast<void>(draw_image); static_cast<void>(read_image);static_cast<void>(draw_depth);static_cast<void>(read_depth);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BindMultisampleDefault(const std::shared_ptr<EglSurfaceResources>& draw) {
#if OGPLAY_HAS_ANGLE
    multisample_framebuffer_ = 0U;
    std::erase_if(multisample_targets_, [&](const MultisampleTarget& target) {
        if (!target.surface.expired()) return false;
        glDeleteFramebuffers(1, &target.framebuffer);
        return true;
    });
    // The samples live with this context: rebinding a surface keeps its image.
    for (const auto& target : multisample_targets_)
        if (target.surface.lock() == draw) multisample_framebuffer_ = target.framebuffer;
    if (multisample_framebuffer_ == 0U) {
        try {
            multisample_framebuffer_ = CreateMultisampleFramebuffer(
                color_format_, depth_bits_, stencil_bits_, multisample_samples_, draw->Width(), draw->Height());
            if (packed_default_) {
                ClearPackedMultisampleColor();
                RequireNoError("packed multisample color initialization");
            }
            multisample_targets_.push_back({draw, multisample_framebuffer_});
        } catch (...) {
            if (multisample_framebuffer_) {
                glDeleteFramebuffers(1, &multisample_framebuffer_);
                multisample_framebuffer_ = 0U;
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                              ResolveFramebuffer(GL_DRAW_FRAMEBUFFER, guest_framebuffer_bindings_[0], false));
            glBindFramebuffer(GL_READ_FRAMEBUFFER,
                              ResolveFramebuffer(GL_READ_FRAMEBUFFER, guest_framebuffer_bindings_[1], false));
            throw;
        }
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                      ResolveFramebuffer(GL_DRAW_FRAMEBUFFER, guest_framebuffer_bindings_[0], false));
    glBindFramebuffer(GL_READ_FRAMEBUFFER,
                      ResolveFramebuffer(GL_READ_FRAMEBUFFER, guest_framebuffer_bindings_[1], false));
    RequireNoError("multisample framebuffer bind");
#else
    static_cast<void>(draw);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ResolveMultisample() {
#if OGPLAY_HAS_ANGLE
    if (multisample_framebuffer_ == 0U || !IsCurrentOnCallingThread()) return;
    ResolveMultisampleFramebuffer(multisample_framebuffer_, packed_framebuffers_[0], width_, height_);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                      ResolveFramebuffer(GL_DRAW_FRAMEBUFFER, guest_framebuffer_bindings_[0], false));
    glBindFramebuffer(GL_READ_FRAMEBUFFER,
                      ResolveFramebuffer(GL_READ_FRAMEBUFFER, guest_framebuffer_bindings_[1], false));
    RequireNoError("multisample resolve");
#endif
}

void AngleFrame::ResolveMultisampleForRead() {
    if (multisample_framebuffer_ != 0U && guest_framebuffer_bindings_[1] == 0U) ResolveMultisample();
}

std::uint32_t AngleFrame::ResolveFramebuffer(std::uint32_t target,std::uint32_t guest,bool create) {
    if (!private_default_) return guest;
    if (!guest && target != 0x8CA8U && multisample_framebuffer_) return multisample_framebuffer_;
    if (!guest) return packed_framebuffers_[target==0x8CA8U ? 1U : 0U];
    if (const auto found=framebuffer_names_.find(guest);found!=framebuffer_names_.end()) return found->second;
    if (!create) return 0;
#if OGPLAY_HAS_ANGLE
    GLuint native{};glGenFramebuffers(1,&native);RequireNoError("glGenFramebuffers");
    framebuffer_names_.emplace(guest,native);return native;
#else
    throw EglLifecycleError(EglOperation::unavailable,0);
#endif
}
std::int32_t AngleFrame::GuestFramebufferBinding(std::int32_t native) const {
    if (!private_default_) return native;
    if (!native || static_cast<std::uint32_t>(native) == multisample_framebuffer_ ||
        static_cast<std::uint32_t>(native) == packed_framebuffers_[0] ||
        static_cast<std::uint32_t>(native) == packed_framebuffers_[1])
        return 0;
    for (const auto& [guest,host]:framebuffer_names_) if (host==static_cast<std::uint32_t>(native)) return static_cast<std::int32_t>(guest);
    throw std::logic_error("unowned native framebuffer binding");
}
bool AngleFrame::IsDefaultFramebufferTarget(std::uint32_t target) const {
    return private_default_ && guest_framebuffer_bindings_[target == 0x8CA8U ? 1U : 0U] == 0;
}

std::vector<std::uint32_t> AngleFrame::GenerateFramebuffers(
    const std::size_t count) {
    ValidateCount(count, "framebuffer");
#if OGPLAY_HAS_ANGLE
    if (private_default_) {
        std::vector<std::uint32_t> names;
        names.reserve(count);
        for (std::size_t i=0;i<count;++i) {
            while (!next_framebuffer_name_ || framebuffer_names_.contains(next_framebuffer_name_)) ++next_framebuffer_name_;
            const auto guest=next_framebuffer_name_++;ResolveFramebuffer(GL_FRAMEBUFFER,guest,true);names.push_back(guest);
        }
        return names;
    }
    std::vector<std::uint32_t> names(count);
    glGenFramebuffers(static_cast<GLsizei>(count), names.data());
    RequireNoError("glGenFramebuffers");
    return names;
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DeleteFramebuffers(
    const std::span<const std::uint32_t> framebuffers) {
    ValidateCount(framebuffers.size(), "framebuffer");
#if OGPLAY_HAS_ANGLE
    if (private_default_) {
        for (const auto guest:framebuffers) {
            const auto found=framebuffer_names_.find(guest);
            if (!guest || found==framebuffer_names_.end()) continue;
            glDeleteFramebuffers(1,&found->second);framebuffer_names_.erase(found);
            for (std::size_t i=0;i<2;++i) if (guest_framebuffer_bindings_[i]==guest) {
                guest_framebuffer_bindings_[i]=0;
                const GLenum binding = i ? GL_READ_FRAMEBUFFER : GL_DRAW_FRAMEBUFFER;
                glBindFramebuffer(binding, ResolveFramebuffer(binding, 0, false));
            }
        }
        RequireNoError("glDeleteFramebuffers");return;
    }
    glDeleteFramebuffers(static_cast<GLsizei>(framebuffers.size()),
                         framebuffers.data());
    RequireNoError("glDeleteFramebuffers");
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BindFramebuffer(const std::uint32_t target,
                                 const std::uint32_t framebuffer) {
#if OGPLAY_HAS_ANGLE
    if (target!=GL_FRAMEBUFFER && target!=GL_READ_FRAMEBUFFER && target!=GL_DRAW_FRAMEBUFFER)
        throw GlesApiError("glBindFramebuffer",GL_INVALID_ENUM);
    if (private_default_ && target == GL_FRAMEBUFFER) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,ResolveFramebuffer(GL_DRAW_FRAMEBUFFER,framebuffer,true));
        glBindFramebuffer(GL_READ_FRAMEBUFFER,ResolveFramebuffer(GL_READ_FRAMEBUFFER,framebuffer,true));
    } else
        glBindFramebuffer(target, ResolveFramebuffer(target, framebuffer, true));
    RequireNoError("glBindFramebuffer");
    if (private_default_) {
        if (target!=GL_READ_FRAMEBUFFER) guest_framebuffer_bindings_[0]=framebuffer;
        if (target!=GL_DRAW_FRAMEBUFFER) guest_framebuffer_bindings_[1]=framebuffer;
    }
#else
    static_cast<void>(target); static_cast<void>(framebuffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::uint32_t AngleFrame::CheckFramebufferStatus(const std::uint32_t target) {
#if OGPLAY_HAS_ANGLE
    const auto status = glCheckFramebufferStatus(target);
    RequireNoError("glCheckFramebufferStatus");
    return status;
#else
    static_cast<void>(target);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::IsFramebuffer(const std::uint32_t framebuffer) {
#if OGPLAY_HAS_ANGLE
    if (private_default_ && (!framebuffer || !framebuffer_names_.contains(framebuffer))) return false;
    const auto result = glIsFramebuffer(ResolveFramebuffer(GL_FRAMEBUFFER,framebuffer,false)) == GL_TRUE;
    RequireNoError("glIsFramebuffer");
    return result;
#else
    static_cast<void>(framebuffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetFramebufferAttachmentParameter(
    const std::uint32_t target, const std::uint32_t attachment,
    const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    auto host_attachment=attachment;
    if (IsDefaultFramebufferTarget(target)) {
        if (ClientVersion()<3 || attachment!=GL_BACK)
            throw GlesApiError("glGetFramebufferAttachmentParameteriv",GL_INVALID_OPERATION);
        if (parameter==GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) return GL_FRAMEBUFFER_DEFAULT;
        if (parameter==GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) return 0;
        host_attachment=GL_COLOR_ATTACHMENT0;
    }
    GLint value{};
    glGetFramebufferAttachmentParameteriv(target, host_attachment, parameter,
                                           &value);
    RequireNoError("glGetFramebufferAttachmentParameteriv");
    return value;
#else
    static_cast<void>(target); static_cast<void>(attachment);
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::uint32_t> AngleFrame::GenerateRenderbuffers(
    const std::size_t count) {
    ValidateCount(count, "renderbuffer");
#if OGPLAY_HAS_ANGLE
    std::vector<std::uint32_t> names(count);
    glGenRenderbuffers(static_cast<GLsizei>(count), names.data());
    RequireNoError("glGenRenderbuffers");
    return names;
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DeleteRenderbuffers(
    const std::span<const std::uint32_t> renderbuffers) {
    ValidateCount(renderbuffers.size(), "renderbuffer");
#if OGPLAY_HAS_ANGLE
    glDeleteRenderbuffers(static_cast<GLsizei>(renderbuffers.size()),
                          renderbuffers.data());
    RequireNoError("glDeleteRenderbuffers");
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BindRenderbuffer(const std::uint32_t target,
                                  const std::uint32_t renderbuffer) {
#if OGPLAY_HAS_ANGLE
    glBindRenderbuffer(target, renderbuffer);
    RequireNoError("glBindRenderbuffer");
#else
    static_cast<void>(target); static_cast<void>(renderbuffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::IsRenderbuffer(const std::uint32_t renderbuffer) {
#if OGPLAY_HAS_ANGLE
    const auto result = glIsRenderbuffer(renderbuffer) == GL_TRUE;
    RequireNoError("glIsRenderbuffer");
    return result;
#else
    static_cast<void>(renderbuffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetRenderbufferParameter(
    const std::uint32_t target, const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    GLint value{};
    glGetRenderbufferParameteriv(target, parameter, &value);
    RequireNoError("glGetRenderbufferParameteriv");
    return value;
#else
    static_cast<void>(target); static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::RenderbufferStorage(
    const std::uint32_t target, const std::uint32_t internal_format,
    const std::int32_t width, const std::int32_t height) {
#if OGPLAY_HAS_ANGLE
    glRenderbufferStorage(target, internal_format, width, height);
    RequireNoError("glRenderbufferStorage");
#else
    static_cast<void>(target); static_cast<void>(internal_format);
    static_cast<void>(width); static_cast<void>(height);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::FramebufferTexture2D(
    const std::uint32_t target, const std::uint32_t attachment,
    const std::uint32_t texture_target, const std::uint32_t texture,
    const std::int32_t level) {
#if OGPLAY_HAS_ANGLE
    if (IsDefaultFramebufferTarget(target)) throw GlesApiError("glFramebufferTexture2D",GL_INVALID_OPERATION);
    glFramebufferTexture2D(target, attachment, texture_target, texture, level);
    RequireNoError("glFramebufferTexture2D");
#else
    static_cast<void>(target); static_cast<void>(attachment);
    static_cast<void>(texture_target); static_cast<void>(texture);
    static_cast<void>(level);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::FramebufferRenderbuffer(
    const std::uint32_t target, const std::uint32_t attachment,
    const std::uint32_t renderbuffer_target,
    const std::uint32_t renderbuffer) {
#if OGPLAY_HAS_ANGLE
    if (IsDefaultFramebufferTarget(target)) throw GlesApiError("glFramebufferRenderbuffer",GL_INVALID_OPERATION);
    glFramebufferRenderbuffer(target, attachment, renderbuffer_target,
                              renderbuffer);
    RequireNoError("glFramebufferRenderbuffer");
#else
    static_cast<void>(target); static_cast<void>(attachment);
    static_cast<void>(renderbuffer_target); static_cast<void>(renderbuffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

}  // namespace ogplay::gles
