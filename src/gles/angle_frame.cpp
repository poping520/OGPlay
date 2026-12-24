#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/dxt.h"
#include "ogplay/gles/private_buffers.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/hal/clock.h"

#include "ogplay/gles/etc1.h"
#include "ogplay/gles/atc.h"
#include "ogplay/gles/paletted.h"
#include "ogplay/gles/pvrtc.h"
#include "ogplay/gles/guest_transfer.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#if OGPLAY_HAS_ANGLE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES2/gl2ext.h>
#undef GL_GLEXT_PROTOTYPES
#endif

namespace ogplay::gles {

GlesApiError::GlesApiError(const std::string_view operation,
                           const std::uint32_t code)
    : std::runtime_error(std::string(operation) +
                         " failed with GLES error " + std::to_string(code)),
      code_(code) {}

std::uint32_t GlesApiError::Code() const noexcept { return code_; }

namespace {

#if OGPLAY_HAS_ANGLE
// ANGLE Metal reads its draw drawable even when EGL_READ names another
// pbuffer. Bind the read drawable for default-framebuffer source operations;
// user FBOs keep their own read binding. Restore EGL currency on every exit.
template <class Operation>
void WithDefaultReadSurface(EglLifecycle& lifecycle, const bool multisampled, Operation&& operation) {
    const auto draw = lifecycle.DrawSurface(), read = lifecycle.ReadSurface();
    if (!draw || !read || draw == read ||
        lifecycle.Info().backend.renderer != AngleRenderer::metal) {
        operation();
        return;
    }
    GLint binding{};
    // A multisampled default framebuffer separates draw from read in ES2 too.
    glGetIntegerv(lifecycle.Info().client_version >= 3 || multisampled ? 0x8CAAU : GL_FRAMEBUFFER_BINDING, &binding);
    if (binding != 0) { operation(); return; }
    lifecycle.BindSurfaces(read, read);
    try { operation(); }
    catch (...) { lifecycle.BindSurfaces(draw, read); throw; }
    lifecycle.BindSurfaces(draw, read);
}

// Software-decompressed images are tightly packed host bytes, independent of guest unpack state.
class ScopedTightUnpack final {
public:
    explicit ScopedTightUnpack(bool es3) : es3_(es3) {
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (es3_) {
            glGetIntegerv(0x88EFU, &buffer_);
            glBindBuffer(0x88ECU, 0U);
            for (std::size_t i = 0; i < names_.size(); ++i) {
                glGetIntegerv(names_[i], &values_[i]); glPixelStorei(names_[i], 0);
            }
        }
    }
    ~ScopedTightUnpack() {
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment_);
        if (es3_) {
            for (std::size_t i = 0; i < names_.size(); ++i) glPixelStorei(names_[i], values_[i]);
            glBindBuffer(0x88ECU, static_cast<GLuint>(buffer_));
        }
    }
private:
    bool es3_;
    GLint alignment_{4}, buffer_{};
    static constexpr std::array<GLenum, 5> names_{0x0CF2U, 0x0CF3U, 0x0CF4U, 0x806EU, 0x806DU};
    std::array<GLint, 5> values_{};
};
#endif

constexpr std::uint32_t kEtc1Rgb8Oes = 0x8D64U;
constexpr std::uint32_t kEtc1Rgb8LossyDecodeAngle = 0x9690U;

[[nodiscard]] bool HasExtension(const char* const extensions,
                                const std::string_view expected) noexcept {
    if (extensions == nullptr || expected.empty() || expected.find(' ') != expected.npos) {
        return false;
    }
    const std::string_view list{extensions};
    std::size_t offset{};
    while (offset < list.size()) {
        const auto begin = list.find_first_not_of(' ', offset);
        if (begin == list.npos) return false;
        const auto end = list.find(' ', begin);
        if (list.substr(begin, end - begin) == expected) return true;
        if (end == list.npos) return false;
        offset = end + 1U;
    }
    return false;
}

}  // namespace

ExternalTextureContext AngleFrame::UseExternalTexture(const ExternalTextureCall& call) {
#if OGPLAY_HAS_ANGLE
    if (!IsCurrentOnCallingThread()) throw ExternalTextureError(ExternalTextureError::Reason::no_context, "SurfaceTexture has no current EGL context");
    const ExternalTextureContext current{NativeDisplay(), NativeContext()};
    if (call.expected.context && call.expected != current)
        throw ExternalTextureError(ExternalTextureError::Reason::wrong_context, "SurfaceTexture EGL context mismatch");
    if (call.operation == ExternalTextureCall::Operation::query) return current;
    if (call.operation == ExternalTextureCall::Operation::detach) {
        DeleteTextures(std::span(&call.texture, 1)); return current;
    }
    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (!HasExtension(extensions, "GL_OES_EGL_image_external"))
        throw ExternalTextureError(ExternalTextureError::Reason::unsupported, "ANGLE backend has no external texture support");
    if (call.operation == ExternalTextureCall::Operation::bind) {
        BindTexture(GL_TEXTURE_EXTERNAL_OES, call.texture); return current;
    }
    if (!call.width || !call.height || call.width > 4096 || call.height > 4096 ||
        call.rgba.size() != static_cast<std::uint64_t>(call.width) * call.height * 4)
        throw std::invalid_argument("invalid external RGBA image");
    const auto create = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    const auto destroy = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    if (!create || !destroy) throw ExternalTextureError(ExternalTextureError::Reason::unsupported, "ANGLE EGL image import unavailable");
    GLint previous{}; glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    const auto source = GenerateTextures(1).front();
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    try {
        // Actual driver version controls unpack capabilities; an ES2 guest can
        // run on an ANGLE ES3 context with an unpack PBO/row state installed.
        const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        const ScopedTightUnpack unpack(version && std::string_view(version).starts_with("OpenGL ES 3"));
        BindTexture(GL_TEXTURE_2D, source);
        TextureParameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        TextureImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<std::int32_t>(call.width),
                       static_cast<std::int32_t>(call.height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                       std::as_bytes(call.rgba));
        const EGLint attributes[]{EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        image = create(reinterpret_cast<EGLDisplay>(NativeDisplay()),
                       reinterpret_cast<EGLContext>(NativeContext()), EGL_GL_TEXTURE_2D_KHR,
                       reinterpret_cast<EGLClientBuffer>(static_cast<std::uintptr_t>(source)), attributes);
        if (!image) throw ExternalTextureError(ExternalTextureError::Reason::unsupported, "ANGLE rejected RGBA EGL image import");
        BindTexture(GL_TEXTURE_EXTERNAL_OES, call.texture);
        BindEglImage(GL_TEXTURE_EXTERNAL_OES, reinterpret_cast<std::uintptr_t>(image), false);
    } catch (...) {
        if (image) destroy(reinterpret_cast<EGLDisplay>(NativeDisplay()), image);
        DeleteTextures(std::span(&source, 1)); BindTexture(GL_TEXTURE_2D, static_cast<std::uint32_t>(previous));
        throw;
    }
    destroy(reinterpret_cast<EGLDisplay>(NativeDisplay()), image);
    DeleteTextures(std::span(&source, 1)); BindTexture(GL_TEXTURE_2D, static_cast<std::uint32_t>(previous));
    return current;
#else
    static_cast<void>(call);
    throw ExternalTextureError(ExternalTextureError::Reason::unsupported, "ANGLE unavailable");
#endif
}

AngleFrame AngleFrame::CreatePbuffer(const AngleBackend backend, const std::uint32_t width, const std::uint32_t height,
                                     const int client_version, const ShareContext share_context,
                                     const CompressedTexturePolicy textures, EglContextTrace trace,
                                     EglDisplayMode display_mode) {
    auto api = CreateNativeAngleEglApi(trace, display_mode);
    auto lifecycle = EglLifecycle::CreatePbuffer(*api, backend, width, height, client_version, share_context.handle);
    return AngleFrame(std::move(api), std::move(lifecycle), width, height, textures, share_context);
}

AngleFrame AngleFrame::CreateContext(std::shared_ptr<EglDisplayResources> display, const int client_version,
                                     const ShareContext share_context, const bool rgb,
                                     const CompressedTexturePolicy textures) {
    auto lifecycle = EglLifecycle::CreateContext(std::move(display), client_version, share_context.handle, rgb);
    return AngleFrame(nullptr, std::move(lifecycle), 0U, 0U, textures, share_context);
}

AngleFrame AngleFrame::CreateContext(std::shared_ptr<EglDisplayResources> display, const int client_version,
                                     const ShareContext share_context, const EglColorFormat format,
                                     const CompressedTexturePolicy textures, const std::uint32_t samples) {
    const bool packed=format==EglColorFormat::rgb565 && display->UsesPackedRgbFramebuffer();
    if (samples != 0U && (client_version > 2 || display->MultisampleCount(format) != samples))
        throw EglLifecycleError(EglOperation::create_context, 0x3009U);  // EGL_BAD_MATCH
    std::int32_t depth{}, stencil{};
    if (samples != 0U) {
        depth = display->ConfigAttribute(0x3025U, format);
        stencil = display->ConfigAttribute(0x3026U, format);
    }
    auto lifecycle = EglLifecycle::CreateContext(std::move(display), client_version, share_context.handle, format);
    AngleFrame result(nullptr, std::move(lifecycle), 0, 0, textures, share_context);
    result.packed_default_ = packed;
    result.private_default_ = packed || samples != 0U;
    result.multisample_samples_ = samples;
    result.color_format_ = format;
    result.depth_bits_ = depth;
    result.stencil_bits_ = stencil;
    return result;
}

void AngleFrame::BindSurfaces(std::shared_ptr<EglSurfaceResources> draw,
                              std::shared_ptr<EglSurfaceResources> read) {
    const auto width = draw->Width(), height = draw->Height();
    const auto draw_image=draw->PackedRgbImage(),read_image=read->PackedRgbImage();
    const auto draw_depth=draw->PackedDepthStencilImage(),read_depth=read->PackedDepthStencilImage();
    const auto old_draw = lifecycle_.DrawSurface(), old_read = lifecycle_.ReadSurface();
#if OGPLAY_HAS_ANGLE
    const auto previous_display=eglGetCurrentDisplay(), previous_draw=eglGetCurrentSurface(EGL_DRAW), previous_read=eglGetCurrentSurface(EGL_READ);
    const auto previous_context=eglGetCurrentContext();
#endif
    if (old_draw && old_draw != draw) ResolveMultisample();
    lifecycle_.BindSurfaces(draw, std::move(read));
    try {
        if (packed_default_) BindPackedDefault(draw_image,read_image,draw_depth,read_depth);
        if (multisample_samples_ != 0U) BindMultisampleDefault(draw);
    } catch (...) {
        if (old_draw && old_read) lifecycle_.BindSurfaces(old_draw,old_read);
        else lifecycle_.MarkNotCurrent();
#if OGPLAY_HAS_ANGLE
        if (previous_context != EGL_NO_CONTEXT) eglMakeCurrent(previous_display,previous_draw,previous_read,previous_context);
        else eglMakeCurrent(reinterpret_cast<EGLDisplay>(NativeDisplay()),EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
#endif
        throw;
    }
    width_ = width; height_ = height;
}

AngleFrame::AngleFrame(std::unique_ptr<EglApi> api, EglLifecycle lifecycle, const std::uint32_t width,
                       const std::uint32_t height, const CompressedTexturePolicy textures, const ShareContext& share)
    : api_(std::move(api)), lifecycle_(std::move(lifecycle)), texture_policy_(textures), width_(width),
      height_(height) {
    InitDxt1Swizzles(share);
}

AngleFrame::~AngleFrame() = default;
AngleFrame::AngleFrame(AngleFrame&&) noexcept = default;
AngleFrame& AngleFrame::operator=(AngleFrame&&) noexcept = default;

void AngleFrame::BindCurrentOnCallingThread() {
    lifecycle_.BindCurrentOnCallingThread();
}

void AngleFrame::ReleaseCurrent() {
    ResolveMultisample();
    lifecycle_.ReleaseCurrent();
}

EglHandle AngleFrame::NativeContext() const noexcept {
    return lifecycle_.NativeContext();
}

EglHandle AngleFrame::NativeDisplay() const noexcept { return lifecycle_.NativeDisplay(); }
EglHandle AngleFrame::NativeSurface() const noexcept { return lifecycle_.NativeSurface(); }

bool AngleFrame::IsCurrentOnCallingThread() const noexcept {
#if OGPLAY_HAS_ANGLE
    const auto current = eglGetCurrentContext();
    return current != EGL_NO_CONTEXT &&
           reinterpret_cast<EglHandle>(current) == NativeContext();
#else
    return false;
#endif
}

void AngleFrame::Viewport(const std::int32_t x, const std::int32_t y,
                          const std::int32_t width,
                          const std::int32_t height) {
    if (width < 0 || height < 0) {
        throw std::invalid_argument("ANGLE viewport dimensions must not be negative");
    }
#if OGPLAY_HAS_ANGLE
    glViewport(x, y, width, height);
    RequireNoError("glViewport");
#else
    static_cast<void>(x);
    static_cast<void>(y);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Scissor(const std::int32_t x, const std::int32_t y,
                         const std::int32_t width,
                         const std::int32_t height) {
    if (width < 0 || height < 0) {
        throw std::invalid_argument("ANGLE scissor dimensions must not be negative");
    }
#if OGPLAY_HAS_ANGLE
    glScissor(x, y, width, height);
    RequireNoError("glScissor");
#else
    static_cast<void>(x);
    static_cast<void>(y);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::SetScissorEnabled(const bool enabled) {
#if OGPLAY_HAS_ANGLE
    if (enabled) glEnable(GL_SCISSOR_TEST);
    else glDisable(GL_SCISSOR_TEST);
    RequireNoError(enabled ? "glEnable(GL_SCISSOR_TEST)"
                           : "glDisable(GL_SCISSOR_TEST)");
#else
    static_cast<void>(enabled);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ClearColor(const float red, const float green,
                            const float blue, const float alpha) {
#if OGPLAY_HAS_ANGLE
    glClearColor(red, green, blue, alpha);
    RequireNoError("glClearColor");
#else
    static_cast<void>(red);
    static_cast<void>(green);
    static_cast<void>(blue);
    static_cast<void>(alpha);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ClearDepth(const float depth) {
#if OGPLAY_HAS_ANGLE
    glClearDepthf(depth);
    RequireNoError("glClearDepthf");
#else
    static_cast<void>(depth);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Clear(const std::uint32_t mask) {
#if OGPLAY_HAS_ANGLE
    glClear(mask);
    RequireNoError("glClear");
    ++clear_count_;
#else
    static_cast<void>(mask);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::uint32_t AngleFrame::CreateShader(const std::uint32_t type) {
#if OGPLAY_HAS_ANGLE
    const auto shader = glCreateShader(type);
    RequireNoError("glCreateShader");
    return shader;
#else
    static_cast<void>(type);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ShaderSource(const std::uint32_t shader,
                              const std::span<const std::string> sources) {
    if (sources.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE shader source count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    std::vector<const char*> pointers;
    std::vector<GLint> lengths;
    pointers.reserve(sources.size());
    lengths.reserve(sources.size());
    for (const auto& source : sources) {
        if (source.size() > static_cast<std::size_t>(std::numeric_limits<GLint>::max())) {
            throw std::length_error("ANGLE shader source length overflows GLint");
        }
        pointers.push_back(source.data());
        lengths.push_back(static_cast<GLint>(source.size()));
    }
    glShaderSource(shader, static_cast<GLsizei>(sources.size()),
                   pointers.data(), lengths.data());
    RequireNoError("glShaderSource");
#else
    static_cast<void>(shader);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::CompileShader(const std::uint32_t shader) {
#if OGPLAY_HAS_ANGLE
    glCompileShader(shader);
    RequireNoError("glCompileShader");
    ++shader_compile_count_;
#else
    static_cast<void>(shader);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetShaderParameter(const std::uint32_t shader,
                                             const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    GLint value{};
    glGetShaderiv(shader, parameter, &value);
    RequireNoError("glGetShaderiv");
    return value;
#else
    static_cast<void>(shader);
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DeleteShader(const std::uint32_t shader) {
#if OGPLAY_HAS_ANGLE
    glDeleteShader(shader);
    RequireNoError("glDeleteShader");
#else
    static_cast<void>(shader);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::IsShader(const std::uint32_t shader) {
#if OGPLAY_HAS_ANGLE
    const auto result = glIsShader(shader) == GL_TRUE;
    RequireNoError("glIsShader");
    return result;
#else
    static_cast<void>(shader);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::uint32_t AngleFrame::CreateProgram() {
#if OGPLAY_HAS_ANGLE
    const auto program = glCreateProgram();
    RequireNoError("glCreateProgram");
    return program;
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::AttachShader(const std::uint32_t program,
                              const std::uint32_t shader) {
#if OGPLAY_HAS_ANGLE
    glAttachShader(program, shader);
    RequireNoError("glAttachShader");
#else
    static_cast<void>(program);
    static_cast<void>(shader);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DetachShader(const std::uint32_t program,
                              const std::uint32_t shader) {
#if OGPLAY_HAS_ANGLE
    glDetachShader(program, shader);
    RequireNoError("glDetachShader");
#else
    static_cast<void>(program); static_cast<void>(shader);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BindAttribLocation(const std::uint32_t program,
                                    const std::uint32_t index,
                                    const std::string& name) {
#if OGPLAY_HAS_ANGLE
    glBindAttribLocation(program, index, name.c_str());
    RequireNoError("glBindAttribLocation");
#else
    static_cast<void>(program); static_cast<void>(index);
    static_cast<void>(name);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::LinkProgram(const std::uint32_t program) {
#if OGPLAY_HAS_ANGLE
    glLinkProgram(program);
    RequireNoError("glLinkProgram");
    ++program_link_count_;
#else
    static_cast<void>(program);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ValidateProgram(const std::uint32_t program) {
#if OGPLAY_HAS_ANGLE
    glValidateProgram(program);
    RequireNoError("glValidateProgram");
#else
    static_cast<void>(program);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetProgramParameter(const std::uint32_t program,
                                              const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    GLint value{};
    glGetProgramiv(program, parameter, &value);
    RequireNoError("glGetProgramiv");
    return value;
#else
    static_cast<void>(program);
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetAttribLocation(const std::uint32_t program,
                                            const std::string& name) {
#if OGPLAY_HAS_ANGLE
    const auto location = glGetAttribLocation(program, name.c_str());
    RequireNoError("glGetAttribLocation");
    return location;
#else
    static_cast<void>(program);
    static_cast<void>(name);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetUniformLocation(const std::uint32_t program,
                                             const std::string& name) {
#if OGPLAY_HAS_ANGLE
    const auto location = glGetUniformLocation(program, name.c_str());
    RequireNoError("glGetUniformLocation");
    return location;
#else
    static_cast<void>(program);
    static_cast<void>(name);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::UseProgram(const std::uint32_t program) {
#if OGPLAY_HAS_ANGLE
    glUseProgram(program);
    RequireNoError("glUseProgram");
#else
    static_cast<void>(program);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DeleteProgram(const std::uint32_t program) {
#if OGPLAY_HAS_ANGLE
    glDeleteProgram(program);
    RequireNoError("glDeleteProgram");
#else
    static_cast<void>(program);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::IsProgram(const std::uint32_t program) {
#if OGPLAY_HAS_ANGLE
    const auto result = glIsProgram(program) == GL_TRUE;
    RequireNoError("glIsProgram");
    return result;
#else
    static_cast<void>(program);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::uint32_t> AngleFrame::GenerateBuffers(const std::size_t count) {
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE buffer count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    std::vector<std::uint32_t> buffers(count);
    glGenBuffers(static_cast<GLsizei>(count), buffers.data());
    RequireNoError("glGenBuffers");
    return buffers;
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::uint32_t> AngleFrame::GeneratePrivateBuffers(const std::size_t count, const std::uint32_t target) {
    return GeneratePrivateBufferNames(count, target);
}

void AngleFrame::DeletePrivateBuffers(const std::span<const std::uint32_t> buffers) {
    DeletePrivateBufferNames(buffers);
}

void AngleFrame::DeleteBuffers(const std::span<const std::uint32_t> buffers) {
    if (buffers.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE buffer count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    glDeleteBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    RequireNoError("glDeleteBuffers");
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BindBuffer(const std::uint32_t target, const std::uint32_t buffer) {
#if OGPLAY_HAS_ANGLE
    glBindBuffer(target, buffer);
    RequireNoError("glBindBuffer");
#else
    static_cast<void>(target); static_cast<void>(buffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BufferData(
    const std::uint32_t target, const std::uint32_t byte_size,
    const std::optional<std::span<const std::byte>> data,
    const std::uint32_t usage) {
    if (data.has_value() && data->size() != byte_size) {
        throw std::invalid_argument("ANGLE buffer data size does not match its payload");
    }
#if OGPLAY_HAS_ANGLE
    glBufferData(target, static_cast<GLsizeiptr>(byte_size),
                 data.has_value() ? data->data() : nullptr, usage);
    RequireNoError("glBufferData");
#else
    static_cast<void>(target); static_cast<void>(usage);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BufferSubData(
    const std::uint32_t target, const std::int32_t offset,
    const std::span<const std::byte> data) {
#if OGPLAY_HAS_ANGLE
    glBufferSubData(target, static_cast<GLintptr>(offset),
                    static_cast<GLsizeiptr>(data.size()), data.data());
    RequireNoError("glBufferSubData");
#else
    static_cast<void>(target); static_cast<void>(offset); static_cast<void>(data);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetBufferParameter(const std::uint32_t target,
                                             const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    GLint value{};
    glGetBufferParameteriv(target, parameter, &value);
    RequireNoError("glGetBufferParameteriv");
    return value;
#else
    static_cast<void>(target); static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::byte* AngleFrame::MapBufferOes(const std::uint32_t target,
                                    const std::uint32_t access) {
#if OGPLAY_HAS_ANGLE
    auto* const mapped = glMapBufferOES(target, access);
    RequireNoError("glMapBufferOES");
    return static_cast<std::byte*>(mapped);
#else
    static_cast<void>(target); static_cast<void>(access);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::UnmapBufferOes(const std::uint32_t target) {
#if OGPLAY_HAS_ANGLE
    const auto result = glUnmapBufferOES(target) == GL_TRUE;
    RequireNoError("glUnmapBufferOES");
    return result;
#else
    static_cast<void>(target);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::HasMappedBufferPointerOes(
    const std::uint32_t target, const std::uint32_t parameter) {
    return MappedBufferPointerOes(target, parameter) != nullptr;
}

std::vector<std::byte> AngleFrame::ReadBufferRange(
    const std::uint32_t target, const std::uint32_t offset,
    const std::uint64_t length) {
#if OGPLAY_HAS_ANGLE
    const auto size = GetBufferParameter(target, GL_BUFFER_SIZE);
    if (size < 0 || offset > static_cast<std::uint32_t>(size) ||
        length > static_cast<std::uint32_t>(size) - offset) {
        throw GlesApiError("buffer read range", GL_INVALID_OPERATION);
    }
    if (length > kDefaultGuestTransferLimit) {
        throw GuestTransferError("buffer read exceeds transfer budget");
    }
    if (GetBufferParameter(target, GL_BUFFER_MAPPED_OES) != 0) {
        throw GlesApiError("buffer read while mapped", GL_INVALID_OPERATION);
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(length));
    if (bytes.empty()) return bytes;
    const bool core = lifecycle_.Info().client_version >= 3;
    if (!core && !HasExtension(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)),
                               "GL_EXT_map_buffer_range")) {
        throw std::runtime_error("ANGLE buffer read requires GL_EXT_map_buffer_range");
    }
    auto* mapped = core ? MapBufferRange(target, static_cast<std::int32_t>(offset),
                                        static_cast<std::int32_t>(length), GL_MAP_READ_BIT_EXT)
                        : static_cast<std::byte*>(glMapBufferRangeEXT(
                              target, offset, static_cast<GLsizeiptr>(length), GL_MAP_READ_BIT_EXT));
    if (!core) RequireNoError("glMapBufferRangeEXT");
    if (!mapped) throw GlesApiError("buffer read mapping", GL_INVALID_OPERATION);
    std::copy_n(mapped, bytes.size(), bytes.begin());
    if (!(core ? UnmapBuffer(target) : UnmapBufferOes(target))) {
        throw GlesApiError("buffer read contents", GL_INVALID_OPERATION);
    }
    return bytes;
#else
    static_cast<void>(target); static_cast<void>(offset); static_cast<void>(length);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::byte* AngleFrame::MappedBufferPointerOes(
    const std::uint32_t target, const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    void* mapped{};
    glGetBufferPointervOES(target, parameter, &mapped);
    RequireNoError("glGetBufferPointervOES");
    return static_cast<std::byte*>(mapped);
#else
    static_cast<void>(target); static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::byte* AngleFrame::MapBufferRangeCompat(std::uint32_t target,
    std::int32_t offset, std::int32_t length, std::uint32_t access) {
#if OGPLAY_HAS_ANGLE
    if (ClientVersion() >= 3) return MapBufferRange(target, offset, length, access);
    if (!HasExtension(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)),
                      "GL_EXT_map_buffer_range"))
        throw GlesApiError("ANGLE range mapping is unavailable", GL_INVALID_OPERATION);
    auto* result = glMapBufferRangeEXT(target, offset, length, access);
    RequireNoError("glMapBufferRangeEXT");
    return static_cast<std::byte*>(result);
#else
    static_cast<void>(target); static_cast<void>(offset);
    static_cast<void>(length); static_cast<void>(access);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::FlushMappedBufferRangeCompat(std::uint32_t target,
    std::int32_t offset, std::int32_t length) {
#if OGPLAY_HAS_ANGLE
    if (ClientVersion() >= 3) {
        const std::array args{target, static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(length)};
        static_cast<void>(InvokeGles3Scalar(29U, args));
        return;
    }
    glFlushMappedBufferRangeEXT(target, offset, length);
    RequireNoError("glFlushMappedBufferRange");
#else
    static_cast<void>(target); static_cast<void>(offset); static_cast<void>(length);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::IsBuffer(const std::uint32_t buffer) {
#if OGPLAY_HAS_ANGLE
    const auto result = glIsBuffer(buffer) == GL_TRUE;
    RequireNoError("glIsBuffer");
    return result;
#else
    static_cast<void>(buffer);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::uint32_t> AngleFrame::GenerateTextures(const std::size_t count) {
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE texture count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    std::vector<std::uint32_t> textures(count);
    glGenTextures(static_cast<GLsizei>(count), textures.data());
    RequireNoError("glGenTextures");
    return textures;
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DeleteTextures(const std::span<const std::uint32_t> textures) {
    if (textures.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE texture count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    RequireNoError("glDeleteTextures");
    DeleteDxt1Levels(textures);
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ActiveTexture(const std::uint32_t texture) {
#if OGPLAY_HAS_ANGLE
    glActiveTexture(texture); RequireNoError("glActiveTexture");
    highest_texture_unit_ = std::max(highest_texture_unit_, texture - GL_TEXTURE0);
#else
    static_cast<void>(texture); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BindTexture(const std::uint32_t target, const std::uint32_t texture) {
#if OGPLAY_HAS_ANGLE
    glBindTexture(target, texture); RequireNoError("glBindTexture");
#else
    static_cast<void>(target); static_cast<void>(texture);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::PixelStore(const std::uint32_t parameter, const std::int32_t value) {
#if OGPLAY_HAS_ANGLE
    glPixelStorei(parameter, value); RequireNoError("glPixelStorei");
#else
    static_cast<void>(parameter); static_cast<void>(value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::TextureParameter(const std::uint32_t target,
                                  const std::uint32_t parameter,
                                  const std::int32_t value) {
#if OGPLAY_HAS_ANGLE
    glTexParameteri(target, parameter, value);
    RequireNoError("glTexParameteri");
    UpdateTextureSwizzle(target, parameter);
#else
    static_cast<void>(target); static_cast<void>(parameter); static_cast<void>(value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::TextureParameterFloat(const std::uint32_t target,
                                       const std::uint32_t parameter,
                                       const float value) {
#if OGPLAY_HAS_ANGLE
    glTexParameterf(target, parameter, value);
    RequireNoError("glTexParameterf");
    UpdateTextureSwizzle(target, parameter);
#else
    static_cast<void>(target);
    static_cast<void>(parameter);
    static_cast<void>(value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::int32_t AngleFrame::GetTextureParameterInteger(
    const std::uint32_t target, const std::uint32_t parameter) {
    if (parameter == 0x1004U || parameter == 0x8E46U || parameter == 0x8B9DU)
        throw GlesApiError("unpublished vector texture query", 0x0500U);
#if OGPLAY_HAS_ANGLE
    GLint value{};
    glGetTexParameteriv(target, parameter, &value);
    RequireNoError("glGetTexParameteriv");
    return ReplacesAlpha(target, parameter) ? GL_ALPHA : value;
#else
    static_cast<void>(target); static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

float AngleFrame::GetTextureParameterFloat(
    const std::uint32_t target, const std::uint32_t parameter) {
    if (parameter == 0x1004U || parameter == 0x8E46U || parameter == 0x8B9DU)
        throw GlesApiError("unpublished vector texture query", 0x0500U);
#if OGPLAY_HAS_ANGLE
    GLfloat value{};
    glGetTexParameterfv(target, parameter, &value);
    RequireNoError("glGetTexParameterfv");
    return ReplacesAlpha(target, parameter) ? GL_ALPHA : value;
#else
    static_cast<void>(target); static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::IsTexture(const std::uint32_t texture) {
#if OGPLAY_HAS_ANGLE
    const auto result = glIsTexture(texture) == GL_TRUE;
    RequireNoError("glIsTexture");
    return result;
#else
    static_cast<void>(texture);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::TextureImage2D(
    const std::uint32_t target, const std::int32_t level,
    const std::int32_t internal_format, const std::int32_t width,
    const std::int32_t height, const std::int32_t border,
    const std::uint32_t format, const std::uint32_t type,
    const std::optional<std::span<const std::byte>> pixels) {
#if OGPLAY_HAS_ANGLE
    glTexImage2D(target, level, internal_format, width, height, border, format, type,
                 pixels.has_value() ? pixels->data() : nullptr);
    RequireNoError("glTexImage2D");
    DefineDxt1Level(target, level, 0);
#else
    static_cast<void>(target); static_cast<void>(level); static_cast<void>(internal_format);
    static_cast<void>(width); static_cast<void>(height); static_cast<void>(border);
    static_cast<void>(format); static_cast<void>(type);
    static_cast<void>(pixels);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

bool AngleFrame::NeedsDxtDecode(const std::uint32_t target, const std::uint32_t format) {
    // The pinned D3D11 swizzle blit does not cover all cube faces or all layers
    // of array mips. Keep the backing format stable across storage and updates.
    if (format == kDxt1Rgb && Backend().renderer == AngleRenderer::d3d11 && target != GL_TEXTURE_2D) return true;
    return IsDxtFormat(format) &&
           !std::ranges::binary_search(TextureCapabilities().native_formats, static_cast<std::int32_t>(format));
}

void AngleFrame::UploadDxt(const std::uint32_t target, const std::int32_t level, const std::uint32_t format,
                           const std::int32_t width, const std::int32_t height, const std::int32_t layers,
                           const std::int32_t border, const std::span<const std::byte> bytes, const bool sub,
                           const std::int32_t x, const std::int32_t y, const std::int32_t z) {
    if (level < 0 || width < 0 || height < 0 || layers < 0 || border || x < 0 || y < 0 || z < 0)
        throw GlesApiError("DXT dimensions", GL_INVALID_VALUE);
    const auto w = static_cast<std::uint32_t>(width), h = static_cast<std::uint32_t>(height),
               d = static_cast<std::uint32_t>(layers);
    const auto pixels = static_cast<std::uint64_t>(w) * h;
    if (d && pixels > kDefaultGuestTransferLimit / 4 / d)
        throw GuestTransferError("decoded DXT exceeds transfer budget");
    if (bytes.size() != DxtImageBytes(w, h, format, d)) throw GlesApiError("DXT imageSize", GL_INVALID_VALUE);
    const auto count = static_cast<std::size_t>(pixels * d);
    auto rgba = std::make_unique_for_overwrite<std::uint32_t[]>(count);
    const auto start = hal::Clock::SteadyTimestampNs();
    DecodeDxtRgba8(w, h, format, bytes, {rgba.get(), count}, d);
    base::PerfAdd(base::PerfCounter::dxt_decode_ns, hal::Clock::SteadyTimestampNs() - start);
    base::PerfAdd(base::PerfCounter::dxt_pixels, count);
    base::PerfAdd(base::PerfCounter::dxt_decodes);
    const ScopedTightUnpack unpack(ClientVersion() >= 3);
    if (target == GL_TEXTURE_2D_ARRAY) {
        if (sub)
            glTexSubImage3D(target, level, x, y, z, width, height, layers, GL_RGBA, GL_UNSIGNED_BYTE, rgba.get());
        else
            glTexImage3D(target, level, GL_RGBA8, width, height, layers, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.get());
    } else {
        if (sub)
            glTexSubImage2D(target, level, x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.get());
        else
            glTexImage2D(target, level, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.get());
    }
    RequireNoError("decoded DXT upload");
    if (!sub) DefineDxt1Level(target, level, 0);
}

void AngleFrame::CompressedTextureImage2D(
    const std::uint32_t target, const std::int32_t level,
    const std::uint32_t internal_format, const std::int32_t width,
    const std::int32_t height, const std::int32_t border,
    const std::span<const std::byte> data) {
#if OGPLAY_HAS_ANGLE
    ValidateCompressedTextureFormat(internal_format);
    if (NeedsDxtDecode(target, internal_format)) {
        if (target != GL_TEXTURE_2D &&
            (target < GL_TEXTURE_CUBE_MAP_POSITIVE_X || target > GL_TEXTURE_CUBE_MAP_NEGATIVE_Z))
            throw GlesApiError("DXT 2D target", GL_INVALID_ENUM);
        return UploadDxt(target, level, internal_format, width, height, 1, border, data, false);
    }
    if (IsAtcFormat(internal_format)) {
        if (width < 0 || height < 0 || level < 0 || border != 0)
            throw GlesApiError("ATC image dimensions", GL_INVALID_VALUE);
        if (target != GL_TEXTURE_2D &&
            (target < GL_TEXTURE_CUBE_MAP_POSITIVE_X || target > GL_TEXTURE_CUBE_MAP_NEGATIVE_Z))
            throw GlesApiError("ATC image target", GL_INVALID_ENUM);
        if (data.size() != AtcImageBytes(static_cast<std::uint32_t>(width),
                                        static_cast<std::uint32_t>(height), internal_format))
            throw GlesApiError("ATC image size", GL_INVALID_VALUE);
        // Keep one portable decoder path, independent of native ATC support.
        const auto rgba = DecodeAtcRgba8(static_cast<std::uint32_t>(width),
                                        static_cast<std::uint32_t>(height), internal_format, data);
        const ScopedTightUnpack unpack(lifecycle_.Info().client_version >= 3);
        glTexImage2D(target, level, GL_RGBA, width, height, border,
                     GL_RGBA, GL_UNSIGNED_BYTE, rgba.empty() ? nullptr : rgba.data());
        RequireNoError("glTexImage2D decoded ATC");
        DefineDxt1Level(target, level, 0);
        return;
    }
    if (IsPalettedFormat(internal_format)) {
        if (target != GL_TEXTURE_2D) throw GlesApiError("paletted image target", GL_INVALID_ENUM);
        const auto base_width = static_cast<std::uint32_t>(width), base_height = static_cast<std::uint32_t>(height);
        // Zero and negative values only: one call defines |level| + 1 levels.
        if (width < 0 || height < 0 || border != 0 || level > 0 ||
            -static_cast<std::int64_t>(level) >= std::max(std::bit_width(std::max(base_width, base_height)), 1))
            throw GlesApiError("paletted image dimensions", GL_INVALID_VALUE);
        const auto levels = static_cast<std::uint32_t>(1 - level);
        if (data.size() < PalettedImageBytes(base_width, base_height, levels, internal_format))
            throw GlesApiError("paletted image size", GL_INVALID_VALUE);
        // One portable path: native ANGLE support is backend specific and lacks multiple levels.
        const auto layout = DescribePalettedFormat(internal_format);
        const ScopedTightUnpack unpack(lifecycle_.Info().client_version >= 3);
        for (std::uint32_t index = 0; index < levels; ++index) {
            const auto pixels = DecodePalettedLevel(base_width, base_height, index, internal_format, data);
            const auto extent = [index](const GLsizei base) { return base == 0 ? 0 : std::max(base >> index, 1); };
            glTexImage2D(target, static_cast<GLint>(index), static_cast<GLint>(layout.format), extent(width),
                         extent(height), 0, layout.format, layout.type, pixels.empty() ? nullptr : pixels.data());
            RequireNoError("glTexImage2D decoded palette");
            DefineDxt1Level(target, static_cast<GLint>(index), 0);
        }
        return;
    }
    constexpr std::uint32_t kPvrtcRgb4 = 0x8c00U;
    constexpr std::uint32_t kPvrtcRgb2 = 0x8c01U;
    constexpr std::uint32_t kPvrtcRgba2 = 0x8c03U;
    const bool pvrtc = internal_format >= kPvrtcRgb4 &&
                       internal_format <= kPvrtcRgba2;
    if (pvrtc) {
        const auto* extensions = reinterpret_cast<const char*>(
            glGetString(GL_EXTENSIONS));
        RequireNoError("glGetString(GL_EXTENSIONS) for PVRTC upload");
        if (!HasExtension(extensions, "GL_IMG_texture_compression_pvrtc")) {
            if (width <= 0 || height <= 0) {
                throw std::invalid_argument(
                    "PVRTC fallback dimensions must be positive");
            }
            const auto bpp = internal_format == kPvrtcRgb2 ||
                                     internal_format == kPvrtcRgba2
                                 ? 2U
                                 : 4U;
            const auto opaque = internal_format == kPvrtcRgb4 ||
                                internal_format == kPvrtcRgb2;
            const auto rgba = DecodePvrtc1Rgba8(
                static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height),
                static_cast<std::uint8_t>(bpp), opaque, data);
            const ScopedTightUnpack unpack(lifecycle_.Info().client_version >= 3);
            glTexImage2D(target, level, GL_RGBA, width, height, border,
                         GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            RequireNoError("glTexImage2D decoded PVRTC");
            DefineDxt1Level(target, level, 0);
            return;
        }
    }
    auto host_format = NativeCompressedFormat(internal_format);
    if (internal_format == kEtc1Rgb8Oes) {
        const auto* extensions = reinterpret_cast<const char*>(
            glGetString(GL_EXTENSIONS));
        RequireNoError("glGetString(GL_EXTENSIONS) for ETC1 upload");
        if (!HasExtension(extensions,
                          "GL_OES_compressed_ETC1_RGB8_texture")) {
            if (!HasExtension(extensions, "GL_ANGLE_lossy_etc_decode")) {
                if (width <= 0 || height <= 0) {
                    throw std::invalid_argument(
                        "ETC1 fallback dimensions must be positive");
                }
                const auto rgba = DecodeEtc1Rgba8(
                    static_cast<std::uint32_t>(width),
                    static_cast<std::uint32_t>(height), data);
                const ScopedTightUnpack unpack(lifecycle_.Info().client_version >= 3);
            glTexImage2D(target, level, GL_RGBA, width, height, border,
                             GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
                RequireNoError("glTexImage2D decoded ETC1");
                DefineDxt1Level(target, level, 0);
                return;
            }
            host_format = kEtc1Rgb8LossyDecodeAngle;
        }
    }
    glCompressedTexImage2D(target, level, host_format, width, height, border,
                           static_cast<GLsizei>(data.size()), data.data());
    RequireNoError("glCompressedTexImage2D");
    DefineDxt1Level(target, level, internal_format);
#else
    static_cast<void>(target); static_cast<void>(level); static_cast<void>(internal_format);
    static_cast<void>(width); static_cast<void>(height); static_cast<void>(border);
    static_cast<void>(data); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::AllocateCompressedTextureImage2D(const std::uint32_t target, const std::int32_t level,
                                                  const std::uint32_t internal_format, const std::int32_t width,
                                                  const std::int32_t height, const std::int32_t border,
                                                  const std::size_t image_size) {
    if (image_size > kDefaultGuestTransferLimit)
        throw GuestTransferError("compressed image exceeds configured size limit");
    // Zeroed blocks make the undefined contents deterministic and share the native, decoded
    // and size-checked paths of a real upload instead of relying on host null handling.
    const std::vector<std::byte> blocks(image_size);
    CompressedTextureImage2D(target, level, internal_format, width, height, border, blocks);
}

void AngleFrame::CopyTextureImage2D(
    const std::uint32_t target, const std::int32_t level,
    const std::uint32_t internal_format, const std::int32_t x,
    const std::int32_t y, const std::int32_t width,
    const std::int32_t height, const std::int32_t border) {
#if OGPLAY_HAS_ANGLE
    ResolveMultisampleForRead();
    WithDefaultReadSurface(lifecycle_, multisample_samples_ != 0U, [&] {
        glCopyTexImage2D(target, level, internal_format, x, y, width, height, border);
        RequireNoError("glCopyTexImage2D");
        DefineDxt1Level(target, level, 0);
    });
#else
    static_cast<void>(target); static_cast<void>(level); static_cast<void>(internal_format);
    static_cast<void>(x); static_cast<void>(y); static_cast<void>(width);
    static_cast<void>(height); static_cast<void>(border);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::TextureSubImage2D(
    const std::uint32_t target, const std::int32_t level,
    const std::int32_t x_offset, const std::int32_t y_offset,
    const std::int32_t width, const std::int32_t height,
    const std::uint32_t format, const std::uint32_t type,
    const std::span<const std::byte> pixels) {
#if OGPLAY_HAS_ANGLE
    glTexSubImage2D(target, level, x_offset, y_offset, width, height, format, type,
                    pixels.data());
    RequireNoError("glTexSubImage2D");
#else
    static_cast<void>(target); static_cast<void>(level); static_cast<void>(x_offset);
    static_cast<void>(y_offset); static_cast<void>(width); static_cast<void>(height);
    static_cast<void>(format); static_cast<void>(type); static_cast<void>(pixels);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::CompressedTextureSubImage2D(
    const std::uint32_t target, const std::int32_t level,
    const std::int32_t x_offset, const std::int32_t y_offset,
    const std::int32_t width, const std::int32_t height,
    const std::uint32_t format, const std::span<const std::byte> data) {
#if OGPLAY_HAS_ANGLE
    ValidateCompressedTextureFormat(format);
    if (NeedsDxtDecode(target, format)) {
        if (target != GL_TEXTURE_2D &&
            (target < GL_TEXTURE_CUBE_MAP_POSITIVE_X || target > GL_TEXTURE_CUBE_MAP_NEGATIVE_Z))
            throw GlesApiError("DXT 2D target", GL_INVALID_ENUM);
        return UploadDxt(target, level, format, width, height, 1, 0, data, true, x_offset, y_offset);
    }
    if (IsAtcFormat(format))
        throw GlesApiError("ATC compressed sub-image", GL_INVALID_OPERATION);
    if (IsPalettedFormat(format)) throw GlesApiError("paletted compressed sub-image", GL_INVALID_OPERATION);
    constexpr std::uint32_t kPvrtcRgb4 = 0x8c00U;
    constexpr std::uint32_t kPvrtcRgb2 = 0x8c01U;
    constexpr std::uint32_t kPvrtcRgba2 = 0x8c03U;
    const auto* extensions = reinterpret_cast<const char*>(
        glGetString(GL_EXTENSIONS));
    RequireNoError("glGetString(GL_EXTENSIONS) for compressed sub-image");
    if (format >= kPvrtcRgb4 && format <= kPvrtcRgba2 &&
        !HasExtension(extensions, "GL_IMG_texture_compression_pvrtc")) {
        if (width <= 0 || height <= 0) {
            throw std::invalid_argument(
                "PVRTC sub-image fallback dimensions must be positive");
        }
        const auto bpp = format == kPvrtcRgb2 || format == kPvrtcRgba2
                             ? 2U
                             : 4U;
        const auto opaque = format == kPvrtcRgb4 || format == kPvrtcRgb2;
        const auto rgba = DecodePvrtc1Rgba8(
            static_cast<std::uint32_t>(width),
            static_cast<std::uint32_t>(height),
            static_cast<std::uint8_t>(bpp), opaque, data);
        const ScopedTightUnpack unpack(lifecycle_.Info().client_version >= 3);
        glTexSubImage2D(target, level, x_offset, y_offset, width, height,
                        GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        RequireNoError("glTexSubImage2D decoded PVRTC");
        return;
    }
    auto host_format = NativeCompressedFormat(format);
    if (format == kEtc1Rgb8Oes &&
        !HasExtension(extensions, "GL_OES_compressed_ETC1_RGB8_texture")) {
        if (!HasExtension(extensions, "GL_ANGLE_lossy_etc_decode")) {
            if (width <= 0 || height <= 0) {
                throw std::invalid_argument(
                    "ETC1 sub-image fallback dimensions must be positive");
            }
            const auto rgba = DecodeEtc1Rgba8(
                static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height), data);
            const ScopedTightUnpack unpack(lifecycle_.Info().client_version >= 3);
            glTexSubImage2D(target, level, x_offset, y_offset, width, height,
                            GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            RequireNoError("glTexSubImage2D decoded ETC1");
            return;
        }
        host_format = kEtc1Rgb8LossyDecodeAngle;
    }
    glCompressedTexSubImage2D(target, level, x_offset, y_offset, width, height,
                              host_format, static_cast<GLsizei>(data.size()),
                              data.data());
    RequireNoError("glCompressedTexSubImage2D");
#else
    static_cast<void>(target); static_cast<void>(level);
    static_cast<void>(x_offset); static_cast<void>(y_offset);
    static_cast<void>(width); static_cast<void>(height);
    static_cast<void>(format); static_cast<void>(data);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::CopyTextureSubImage2D(
    const std::uint32_t target, const std::int32_t level,
    const std::int32_t x_offset, const std::int32_t y_offset,
    const std::int32_t x, const std::int32_t y, const std::int32_t width,
    const std::int32_t height) {
#if OGPLAY_HAS_ANGLE
    ResolveMultisampleForRead();
    WithDefaultReadSurface(lifecycle_, multisample_samples_ != 0U, [&] {
        glCopyTexSubImage2D(target, level, x_offset, y_offset, x, y, width, height);
        RequireNoError("glCopyTexSubImage2D");
    });
#else
    static_cast<void>(target); static_cast<void>(level);
    static_cast<void>(x_offset); static_cast<void>(y_offset);
    static_cast<void>(x); static_cast<void>(y);
    static_cast<void>(width); static_cast<void>(height);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::GenerateMipmap(const std::uint32_t target) {
#if OGPLAY_HAS_ANGLE
    glGenerateMipmap(target); RequireNoError("glGenerateMipmap");
#else
    static_cast<void>(target); throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::SetVertexAttributeEnabled(const std::uint32_t index,
                                            const bool enabled) {
#if OGPLAY_HAS_ANGLE
    if (enabled) glEnableVertexAttribArray(index);
    else glDisableVertexAttribArray(index);
    RequireNoError(enabled ? "glEnableVertexAttribArray" : "glDisableVertexAttribArray");
#else
    static_cast<void>(index); static_cast<void>(enabled);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::VertexAttributePointer(
    const std::uint32_t index, const std::int32_t size,
    const std::uint32_t type, const bool normalized,
    const std::int32_t stride, const std::uint32_t offset) {
#if OGPLAY_HAS_ANGLE
    glVertexAttribPointer(index, size, type, normalized ? GL_TRUE : GL_FALSE,
                          stride, reinterpret_cast<const void*>(
                                      static_cast<std::uintptr_t>(offset)));
    RequireNoError("glVertexAttribPointer");
#else
    static_cast<void>(index); static_cast<void>(size); static_cast<void>(type);
    static_cast<void>(normalized); static_cast<void>(stride); static_cast<void>(offset);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Uniform1f(const std::int32_t location, const float value) {
#if OGPLAY_HAS_ANGLE
    glUniform1f(location, value); RequireNoError("glUniform1f");
#else
    static_cast<void>(location); static_cast<void>(value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Uniform1i(const std::int32_t location, const std::int32_t value) {
#if OGPLAY_HAS_ANGLE
    glUniform1i(location, value); RequireNoError("glUniform1i");
#else
    static_cast<void>(location); static_cast<void>(value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Uniform4f(const std::int32_t location, const float x,
                           const float y, const float z, const float w) {
#if OGPLAY_HAS_ANGLE
    glUniform4f(location, x, y, z, w); RequireNoError("glUniform4f");
#else
    static_cast<void>(location); static_cast<void>(x); static_cast<void>(y);
    static_cast<void>(z); static_cast<void>(w);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::UniformMatrix3(const std::int32_t location,
                                const std::int32_t count,
                                const bool transpose,
                                const std::span<const float> values) {
    if (count < 0 || static_cast<std::size_t>(count) > values.size() / 9U ||
        static_cast<std::size_t>(count) * 9U != values.size()) {
        throw std::invalid_argument("ANGLE matrix count does not match its payload");
    }
#if OGPLAY_HAS_ANGLE
    glUniformMatrix3fv(location, count, transpose ? GL_TRUE : GL_FALSE, values.data());
    RequireNoError("glUniformMatrix3fv");
#else
    static_cast<void>(location); static_cast<void>(transpose);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DrawArrays(const std::uint32_t mode, const std::int32_t first,
                            const std::int32_t count) {
#if OGPLAY_HAS_ANGLE
    const auto mip_scope = CheckDxt1Samplers();
    glDrawArrays(mode, first, count);
    RequireNoError("glDrawArrays");
#else
    static_cast<void>(mode); static_cast<void>(first); static_cast<void>(count);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DrawElements(const std::uint32_t mode,
                              const std::int32_t count,
                              const std::uint32_t type,
                              const std::uint32_t offset) {
#if OGPLAY_HAS_ANGLE
    const auto mip_scope = CheckDxt1Samplers();
    glDrawElements(mode, count, type, reinterpret_cast<const void*>(
                                         static_cast<std::uintptr_t>(offset)));
    RequireNoError("glDrawElements");
#else
    static_cast<void>(mode); static_cast<void>(count);
    static_cast<void>(type); static_cast<void>(offset);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ReadPixels(
    const std::int32_t x, const std::int32_t y,
    const std::int32_t width, const std::int32_t height,
    const std::uint32_t format, const std::uint32_t type,
    const std::span<std::byte> output) {
#if OGPLAY_HAS_ANGLE
    ResolveMultisampleForRead();
    WithDefaultReadSurface(lifecycle_, multisample_samples_ != 0U, [&] {
        glReadPixels(x, y, width, height, format, type, output.data());
        RequireNoError("glReadPixels");
    });
#else
    static_cast<void>(x); static_cast<void>(y); static_cast<void>(width);
    static_cast<void>(height); static_cast<void>(format); static_cast<void>(type);
    static_cast<void>(output);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ReadRgba8(std::vector<std::uint8_t>& result) {
    const auto readback_start = hal::Clock::SteadyTimestampNs();
    constexpr std::uint64_t kChannels = 4;
    const auto pixels = static_cast<std::uint64_t>(width_) * height_;
    if (pixels > std::numeric_limits<std::size_t>::max() / kChannels) {
        throw std::overflow_error("ANGLE frame readback size overflows");
    }
    result.resize(static_cast<std::size_t>(pixels * kChannels));
#if OGPLAY_HAS_ANGLE
    ResolveMultisampleForRead();
    const PresentationReadScope source(*this);
    // Presentation uses host memory with a tight layout even when the guest
    // has a PBO and non-default pixel-store state bound.
    GLint pack_alignment{};
    glGetIntegerv(GL_PACK_ALIGNMENT, &pack_alignment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    const bool es3 = lifecycle_.Info().client_version >= 3;
    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const bool has_pbo = es3 || HasExtension(extensions, "GL_NV_pixel_buffer_object");
    // Metal's direct client-memory read calls Texture::getBytes repeatedly.
    // A pack buffer uses its GPU buffer-copy path, then one synchronized map.
    // Keep this synchronous and private to the presentation readback.
    const bool use_pbo = lifecycle_.Info().backend.renderer == AngleRenderer::metal &&
                         result.size() <= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()) &&
                         (es3 || (has_pbo && HasExtension(extensions, "GL_EXT_map_buffer_range") &&
                                  HasExtension(extensions, "GL_OES_mapbuffer")));
    constexpr std::array<GLenum, 3> pack_names{0x0D02U, 0x0D03U, 0x0D04U};
    std::array<GLint, 3> pack_values{};
    GLint pack_buffer{};
    if (has_pbo) {
        glGetIntegerv(0x88EDU, &pack_buffer);
        glBindBuffer(0x88EBU, 0U);
    }
    if (es3) {
        for (std::size_t index = 0; index < pack_names.size(); ++index) {
            glGetIntegerv(pack_names[index], &pack_values[index]);
            glPixelStorei(pack_names[index], 0);
        }
    }
    const auto restore_pack = [&] {
        glPixelStorei(GL_PACK_ALIGNMENT, pack_alignment);
        if (es3) {
            for (std::size_t index = 0; index < pack_names.size(); ++index)
                glPixelStorei(pack_names[index], pack_values[index]);
        }
        if (has_pbo) glBindBuffer(0x88EBU, static_cast<GLuint>(pack_buffer));
    };
    const auto reverse_rows = HasExtension(
        extensions, "GL_ANGLE_pack_reverse_row_order");
    GLint previous_reverse_rows{};
    if (reverse_rows) {
        glGetIntegerv(GL_PACK_REVERSE_ROW_ORDER_ANGLE, &previous_reverse_rows);
        RequireNoError("glGetIntegerv(GL_PACK_REVERSE_ROW_ORDER_ANGLE)");
        glPixelStorei(GL_PACK_REVERSE_ROW_ORDER_ANGLE, GL_TRUE);
        RequireNoError("glPixelStorei(GL_PACK_REVERSE_ROW_ORDER_ANGLE)");
    }
    GLuint readback_buffer{};
    try {
        if (use_pbo) {
            readback_buffer = GeneratePrivateBuffers(1, 0x88EBU).front();
            glBindBuffer(0x88EBU, readback_buffer);
            glBufferData(0x88EBU, static_cast<GLsizeiptr>(result.size()), nullptr,
                         es3 ? 0x88E1U /* GL_STREAM_READ */ : GL_STREAM_DRAW);
            RequireNoError("presentation glBufferData");
        }
        glReadPixels(0, 0, static_cast<GLsizei>(width_),
                     static_cast<GLsizei>(height_), GL_RGBA, GL_UNSIGNED_BYTE,
                     use_pbo ? nullptr : result.data());
        RequireNoError("glReadPixels");
        if (use_pbo) {
            auto* mapped = es3
                ? MapBufferRange(0x88EBU, 0, static_cast<std::int32_t>(result.size()), 1U)
                : static_cast<std::byte*>(glMapBufferRangeEXT(
                      0x88EBU, 0, static_cast<GLsizeiptr>(result.size()), GL_MAP_READ_BIT_EXT));
            RequireNoError("presentation PBO map");
            if (mapped == nullptr) throw std::runtime_error("presentation PBO map returned null");
            std::memcpy(result.data(), mapped, result.size());
            const auto valid = es3 ? UnmapBuffer(0x88EBU) : glUnmapBufferOES(0x88EBU) == GL_TRUE;
            RequireNoError("presentation PBO unmap");
            if (!valid) throw std::runtime_error("presentation PBO contents invalidated");
            DeletePrivateBuffers({&readback_buffer, 1});
            readback_buffer = 0U;
        }
    } catch (...) {
        if (readback_buffer != 0U) {
            try {
                DeletePrivateBuffers({&readback_buffer, 1});
            } catch (...) {
            }
        }
        if (reverse_rows) {
            glPixelStorei(GL_PACK_REVERSE_ROW_ORDER_ANGLE,
                          previous_reverse_rows);
            static_cast<void>(glGetError());
        }
        restore_pack();
        throw;
    }
    restore_pack();
    if (reverse_rows) {
        glPixelStorei(GL_PACK_REVERSE_ROW_ORDER_ANGLE, previous_reverse_rows);
        RequireNoError("restore GL_PACK_REVERSE_ROW_ORDER_ANGLE");
    } else {
        const auto row_bytes = static_cast<std::size_t>(width_) * kChannels;
        for (std::size_t top = 0, bottom = height_ - 1U; top < bottom;
             ++top, --bottom) {
            const auto top_begin = result.begin() +
                static_cast<std::ptrdiff_t>(top * row_bytes);
            const auto bottom_begin = result.begin() +
                static_cast<std::ptrdiff_t>(bottom * row_bytes);
            std::swap_ranges(
                top_begin,
                top_begin + static_cast<std::ptrdiff_t>(row_bytes),
                bottom_begin);
        }
    }
    ++readback_count_;
    base::PerfAdd(base::PerfCounter::present_readbacks);
    base::PerfAdd(base::PerfCounter::present_readback_ns, hal::Clock::SteadyTimestampNs() - readback_start);
#else
    static_cast<void>(readback_start);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::uint8_t> AngleFrame::ReadRgba8() {
    std::vector<std::uint8_t> result;
    ReadRgba8(result);
    return result;
}

AngleFrameInfo AngleFrame::Info() const noexcept {
    return {width_, height_, clear_count_, readback_count_,
            shader_compile_count_, program_link_count_};
}

void AngleFrame::RequireNoError(const char* const operation) const {
#if OGPLAY_HAS_ANGLE
    const auto error = glGetError();
    if (error != GL_NO_ERROR) {
        throw GlesApiError(operation, error);
    }
#else
    static_cast<void>(operation);
#endif
}

}  // namespace ogplay::gles
