#include "ogplay/gles/window_presenter.h"
#include "ogplay/gles/angle_frame.h"
#include "ogplay/hal/clock.h"

#include <array>
#include <stdexcept>
#include <utility>
#include <thread>
#include <mutex>
#if OGPLAY_HAS_ANGLE
#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#endif

namespace ogplay::gles {
struct WindowPresenter::Impl {
    std::shared_ptr<EglDisplayResources> display;
    std::shared_ptr<hal::NativeWindow> window;
    hal::NativeWindow::Target target;
    std::function<void()> did_present;
    std::recursive_mutex mutex;
    std::thread::id thread;
    bool preparing{};
    std::exception_ptr failure;
#if OGPLAY_HAS_ANGLE
    EGLSurface output{EGL_NO_SURFACE};
    EGLContext context{EGL_NO_CONTEXT};
    GLuint program{}, source_texture{}, overlay_texture{}, vertices{};
    GLint sampler{}, source_size{}, source_scale{}, overlay_area{}, overlay_enabled{}, overlay_dense{},
        source_flipped{};
    GLint source_rgb565{};
    bool normalize_rgb565{};
    std::weak_ptr<EglSurfaceResources> format_source;
    std::uint64_t overlay_generation{};
    std::shared_ptr<EglSurfaceResources> image_source;

    EGLDisplay Display() const { return reinterpret_cast<EGLDisplay>(display->Display()); }

    void CheckEgl(bool ok) {
        if (!ok) throw EglLifecycleError(EglOperation::make_current, static_cast<std::uint32_t>(eglGetError()));
    }

    void CheckGl() {
        if (auto error = glGetError(); error != GL_NO_ERROR) throw GlesApiError("host window presenter", error);
    }

    void PrepareOutput(bool on_owner) {
        auto config = reinterpret_cast<EGLConfig>(display->Config());
        if (on_owner || target.pixel_width) {
            // The output only samples color. Guest pbuffers keep their original
            // D24S8 configs; allocating those attachments at Retina size wastes memory.
            constexpr EGLint attributes[]{EGL_SURFACE_TYPE,
                                          EGL_WINDOW_BIT,
                                          EGL_RENDERABLE_TYPE,
                                          EGL_OPENGL_ES2_BIT,
                                          EGL_RED_SIZE,
                                          8,
                                          EGL_GREEN_SIZE,
                                          8,
                                          EGL_BLUE_SIZE,
                                          8,
                                          EGL_ALPHA_SIZE,
                                          8,
                                          EGL_DEPTH_SIZE,
                                          0,
                                          EGL_STENCIL_SIZE,
                                          0,
                                          EGL_NONE};
            EGLint count{};
            CheckEgl(eglChooseConfig(Display(), attributes, &config, 1, &count));
            if (!count) throw std::runtime_error("host color-only window config unavailable");
        }
        const EGLint fixed[]{EGL_FIXED_SIZE_ANGLE,
                             EGL_TRUE,
                             EGL_WIDTH,
                             static_cast<EGLint>(target.pixel_width),
                             EGL_HEIGHT,
                             static_cast<EGLint>(target.pixel_height),
                             EGL_NONE};
        // Win32 Vulkan uses the immutable child HWND extent directly. The fixed-size
        // extension belongs to the D3D11 path and is absent on this Vulkan display.
        const auto& backend = display->Info().backend;
        const bool win32_vulkan =
            backend.native_platform == AngleNativePlatform::win32 && backend.renderer == AngleRenderer::vulkan;
        output = eglCreateWindowSurface(
            Display(), config, reinterpret_cast<EGLNativeWindowType>(target.handle),
            !win32_vulkan && !target.display && target.pixel_width && target.pixel_height ? fixed : nullptr);
        CheckEgl(output != EGL_NO_SURFACE);
        if (context == EGL_NO_CONTEXT) {
            constexpr EGLint attributes[]{EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
            context = eglCreateContext(Display(), config, EGL_NO_CONTEXT, attributes);
            CheckEgl(context != EGL_NO_CONTEXT);
        }
        if (on_owner) {
            const auto previous_display = eglGetCurrentDisplay();
            const auto previous_context = eglGetCurrentContext();
            const auto draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
            const auto restore = [&] {
                CheckEgl(eglMakeCurrent(previous_display == EGL_NO_DISPLAY ? Display() : previous_display, draw, read,
                                        previous_context));
            };
            try {
                CheckEgl(eglMakeCurrent(Display(), output, output, context));
                CheckEgl(eglSwapInterval(Display(), 0));
                // ANGLE applies the interval lazily in updatePropertiesOnSwap.
                // No drawing has occurred: Metal has no drawable to present.
                CheckEgl(eglSwapBuffers(Display(), output));
                restore();
            } catch (...) {
                restore();
                throw;
            }
        }
    }

    void Initialize() {
        if (program) return;
        constexpr const char* vertex =
            "attribute vec2 p;attribute vec2 t;varying vec2 uv;void main(){uv=t;gl_Position=vec4(p,0.,1.);}";
        constexpr const char* fragment =
            "precision highp float;uniform sampler2D image;uniform sampler2D hud;varying vec2 uv;"
            "uniform vec2 sourceSize;uniform vec2 scale;uniform vec4 hudArea;"
            "uniform bool hasHud;uniform bool denseHud;uniform bool flipped;uniform bool rgb565;"
            // Packed RGB565 sampling can expand bits differently from ANGLE's
            // normalized ReadPixels conversion. Match the CPU path's 8-bit rounding.
            "vec3 rgb(vec2 at){return floor(floor(texture2D(image,at/sourceSize).rgb*vec3(31.,63.,31.)+.5)"
            "*vec3(255./31.,255./63.,255./31.)+.5)/255.;}"
            // Sharp upscaling: a source pixel keeps its colour and blends only within the output pixel that
            // straddles its edge. Whole-number scales sample pixel centres; below 1 this is plain bilinear.
            "void main(){vec2 p=uv*sourceSize;vec2 cell=floor(p);vec2 f=p-cell-.5;"
            "vec2 grow=max(scale,vec2(1.));vec2 keep=.5-.5/grow;"
            "vec2 at=cell+.5+(f-clamp(f,-keep,keep))*grow;vec4 c;"
            "if(rgb565){vec2 b=floor(at-.5)+.5;vec2 t=at-b;"
            "c=vec4(mix(mix(rgb(b),rgb(b+vec2(1.,0.)),t.x),mix(rgb(b+vec2(0.,1.)),rgb(b+vec2(1.)),t.x),t.y),1.);}"
            "else c=texture2D(image,at/sourceSize);"
            // A HUD in source pixels is sharpened with them; a denser one is sampled as it is.
            "if(hasHud){vec2 s=denseHud?p:at;vec2 h=vec2(s.x,flipped?s.y:sourceSize.y-s.y)-hudArea.xy;"
            "if(h.x>=0.&&h.y>=0.&&h.x<hudArea.z&&h.y<hudArea.w){"
            "vec4 o=texture2D(hud,h/hudArea.zw);c=o+c*(1.-o.a);}}gl_FragColor=c;}";
        const auto shader = [&](GLenum type, const char* text) {
            const GLuint name = glCreateShader(type);
            glShaderSource(name, 1, &text, nullptr);
            glCompileShader(name);
            GLint ok{};
            glGetShaderiv(name, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                glDeleteShader(name);
                throw std::runtime_error("host presentation shader compile failed");
            }
            return name;
        };
        const GLuint vs = shader(GL_VERTEX_SHADER, vertex);
        GLuint fs{};
        try {
            fs = shader(GL_FRAGMENT_SHADER, fragment);
        } catch (...) {
            glDeleteShader(vs);
            throw;
        }
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glBindAttribLocation(program, 0, "p");
        glBindAttribLocation(program, 1, "t");
        glLinkProgram(program);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok{};
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) throw std::runtime_error("host presentation program link failed");
        glUseProgram(program);
        sampler = glGetUniformLocation(program, "image");
        glUniform1i(sampler, 0);
        glUniform1i(glGetUniformLocation(program, "hud"), 1);
        source_size = glGetUniformLocation(program, "sourceSize");
        source_scale = glGetUniformLocation(program, "scale");
        overlay_area = glGetUniformLocation(program, "hudArea");
        overlay_enabled = glGetUniformLocation(program, "hasHud");
        overlay_dense = glGetUniformLocation(program, "denseHud");
        source_flipped = glGetUniformLocation(program, "flipped");
        source_rgb565 = glGetUniformLocation(program, "rgb565");
        glGenTextures(1, &source_texture);
        glGenTextures(1, &overlay_texture);
        glGenBuffers(1, &vertices);
        glBindBuffer(GL_ARRAY_BUFFER, vertices);
        // Bottom-left first; pbuffer textures keep GL's origin. Overlay uploads
        // have top-left rows and use the second set of coordinates.
        constexpr std::array<float, 32> quad{-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1,
                                             -1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DITHER);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        CheckGl();
    }

    void Texture(GLuint texture) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    void Draw(const hal::DisplayRect& rect, int height, bool top_left) {
        glViewport(static_cast<GLint>(rect.x), height - static_cast<GLint>(rect.y + rect.height),
                   static_cast<GLsizei>(rect.width), static_cast<GLsizei>(rect.height));
        const std::uintptr_t offset = top_left ? 16 * sizeof(float) : 0;
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(offset));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              reinterpret_cast<const void*>(offset + 2 * sizeof(float)));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
#endif
};

WindowPresenter::WindowPresenter(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

std::shared_ptr<WindowPresenter> WindowPresenter::Create(std::shared_ptr<EglDisplayResources> display,
                                                         std::shared_ptr<hal::NativeWindow> window,
                                                         std::function<void()> did_present) {
    auto impl = std::make_unique<Impl>();
    impl->display = std::move(display);
    impl->window = std::move(window);
    impl->did_present = std::move(did_present);
    auto presenter = std::shared_ptr<WindowPresenter>(new WindowPresenter(std::move(impl)));
    return presenter;
}

void WindowPresenter::Retire() noexcept {
    std::scoped_lock lock(impl_->mutex);
#if OGPLAY_HAS_ANGLE
    if (impl_->output != EGL_NO_SURFACE) {
        // Always noncurrent here: Present restores currency before any safe point.
        eglDestroySurface(impl_->Display(), std::exchange(impl_->output, EGL_NO_SURFACE));
    }
    if (impl_->target.handle) impl_->window->Detach();
    impl_->target = {};
    impl_->preparing = false;
#endif
}

WindowPresenter::~WindowPresenter() {
    Retire();
#if OGPLAY_HAS_ANGLE
    if (impl_->context != EGL_NO_CONTEXT) eglDestroyContext(impl_->Display(), impl_->context);
#endif
}

bool WindowPresenter::Present(const std::shared_ptr<EglSurfaceResources>& source, const PresentationOverlay& overlay) {
#if OGPLAY_HAS_ANGLE
    auto& p = *impl_;
    std::scoped_lock lock(p.mutex);
    if (p.thread != std::this_thread::get_id()) {
        Retire();
        p.thread = std::this_thread::get_id();
        hal::SetThreadWindowMaintenance([weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                std::scoped_lock lock(self->impl_->mutex);
                if (self->impl_->thread == std::this_thread::get_id() &&
                    !self->impl_->window->Current(self->impl_->target))
                    self->Retire();
            }
        });
    }
    if (!source->TextureBindable() && !source->PackedRgbImage())
        throw std::runtime_error("source pbuffer is not texture-bindable");
    if (!p.window->Current(p.target)) Retire();
    if (p.failure) std::rethrow_exception(std::exchange(p.failure, {}));
    if (p.output == EGL_NO_SURFACE) {
        if (p.preparing) return false;
        // Android invalidates on its Java thread and may do so while this thread is
        // parked in a guest wait. The output is noncurrent outside Present, so that
        // thread retires it here. Owner-prepared and fixed-size targets keep their
        // platform's own handoff.
        p.target = p.window->Attach([weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                auto& state = *self->impl_;
                std::scoped_lock retire_lock(state.mutex);
                if (!state.target.prepare_on_owner && !state.target.pixel_width && !state.window->Current(state.target))
                    self->Retire();
            }
        });
        if (!p.target.handle) return false;
        if (p.target.display != p.display->Info().backend.native_display) {
            Retire();
            throw std::runtime_error("native window display changed");
        }
        if (p.target.prepare_on_owner) {
            p.preparing = true;
            const auto generation = p.target.generation;
            p.window->QueueOwnerWork([weak = weak_from_this(), generation] {
                if (const auto self = weak.lock()) {
                    auto& state = *self->impl_;
                    std::scoped_lock owner_lock(state.mutex);
                    if (!state.preparing || state.target.generation != generation) return;
                    if (!state.window->Current(state.target)) {
                        self->Retire();
                        return;
                    }
                    try {
                        state.PrepareOutput(true);
                        state.preparing = false;
                    } catch (...) {
                        state.failure = std::current_exception();
                        self->Retire();
                    }
                }
            });
            return false;
        }
        try {
            p.PrepareOutput(false);
        } catch (...) {
            Retire();
            throw;
        }
    }
    const EGLDisplay old_display = eglGetCurrentDisplay();
    const EGLContext old_context = eglGetCurrentContext();
    const EGLSurface old_draw = eglGetCurrentSurface(EGL_DRAW), old_read = eglGetCurrentSurface(EGL_READ);
    bool bound = false;
    const auto restore = [&] {
        if (bound) {
            eglReleaseTexImage(p.Display(), reinterpret_cast<EGLSurface>(source->Surface()), EGL_BACK_BUFFER);
            bound = false;
        }
        p.CheckEgl(eglMakeCurrent(old_display, old_draw, old_read, old_context));
    };
    try {
        // Imported image siblings need the producer's commands submitted before
        // the unshared host context samples them. No guest error is consumed.
        if (source->PackedRgbImage()) glFlush();
        p.CheckEgl(eglMakeCurrent(p.Display(), p.output, p.output, p.context));
        p.CheckEgl(eglSwapInterval(p.Display(), 0));
        EGLint width{}, height{};
        p.CheckEgl(eglQuerySurface(p.Display(), p.output, EGL_WIDTH, &width));
        p.CheckEgl(eglQuerySurface(p.Display(), p.output, EGL_HEIGHT, &height));
        if (width <= 0 || height <= 0) {
            restore();
            Retire();
            return false;
        }
        p.Initialize();
        // A missing RGB565 config aliases RGBA. Never quantize those frames.
        const auto& backend = p.display->Info().backend;
        // Win32 Vulkan samples RGB565 with the same conversion as the readback blit.
        // Applying the D3D11 normalization here changes 8-bit components by one.
        const bool linux_rgb565 = (backend.native_platform == AngleNativePlatform::x11 ||
                                   backend.native_platform == AngleNativePlatform::wayland) &&
                                  p.display->SupportsRgb565Surface();
        if ((backend.renderer == AngleRenderer::d3d11 || linux_rgb565) && p.format_source.lock() != source) {
            EGLint actual{}, packed{};
            p.CheckEgl(
                eglQuerySurface(p.Display(), reinterpret_cast<EGLSurface>(source->Surface()), EGL_CONFIG_ID, &actual));
            const auto config = reinterpret_cast<EGLConfig>(p.display->Config(EglColorFormat::rgb565));
            if (config) p.CheckEgl(eglGetConfigAttrib(p.Display(), config, EGL_CONFIG_ID, &packed));
            p.normalize_rgb565 = config && actual == packed;
            p.format_source = source;
        }
        glUniform1i(p.source_rgb565, p.normalize_rgb565);
        p.Texture(p.source_texture);
        if (source->PackedRgbImage()) {
            if (p.image_source != source) {
                const auto import =
                    reinterpret_cast<void (*)(GLenum, void*)>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
                if (!import) throw std::runtime_error("host image texture import unavailable");
                import(GL_TEXTURE_2D, reinterpret_cast<void*>(source->PackedRgbImage()));
                p.CheckGl();
                p.image_source = source;
            }
        } else {
            p.CheckEgl(eglBindTexImage(p.Display(), reinterpret_cast<EGLSurface>(source->Surface()), EGL_BACK_BUFFER));
            bound = true;
            p.image_source.reset();
        }
        glDisable(GL_BLEND);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        const auto rect = hal::FitDisplayRect(source->Width(), source->Height(), static_cast<std::uint32_t>(width),
                                              static_cast<std::uint32_t>(height));
        glUniform2f(p.source_size, static_cast<float>(source->Width()), static_cast<float>(source->Height()));
        glUniform2f(p.source_scale, static_cast<float>(rect.width) / static_cast<float>(source->Width()),
                    static_cast<float>(rect.height) / static_cast<float>(source->Height()));
        const bool flip = p.target.flip_texture_y || (backend.native_platform == AngleNativePlatform::win32 &&
                                                      backend.renderer == AngleRenderer::vulkan);
        glUniform1i(p.source_flipped, flip);
        glUniform1i(p.overlay_enabled, !overlay.rgba8.empty());
        glActiveTexture(GL_TEXTURE1);
        p.Texture(p.overlay_texture);
        if (!overlay.rgba8.empty()) {
            const auto overlay_width = overlay.width != 0 ? overlay.width : overlay.area.width;
            const auto overlay_height = overlay.height != 0 ? overlay.height : overlay.area.height;
            glUniform1i(p.overlay_dense, overlay_width != overlay.area.width || overlay_height != overlay.area.height);
            if (p.overlay_generation != overlay.generation) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(overlay_width),
                             static_cast<GLsizei>(overlay_height), 0, GL_RGBA, GL_UNSIGNED_BYTE, overlay.rgba8.data());
                p.overlay_generation = overlay.generation;
            }
            glUniform4f(p.overlay_area, static_cast<float>(overlay.area.x), static_cast<float>(overlay.area.y),
                        static_cast<float>(overlay.area.width), static_cast<float>(overlay.area.height));
        }
        glActiveTexture(GL_TEXTURE0);
        // Sample the small HUD at the same logical position as the source. Rounding
        // a separately scaled integer viewport shifts glyphs at fractional DPI.
        p.Draw(rect, height, flip);
        if (bound) {
            p.CheckEgl(
                eglReleaseTexImage(p.Display(), reinterpret_cast<EGLSurface>(source->Surface()), EGL_BACK_BUFFER));
            bound = false;
        }
        p.CheckGl();
        const auto present_start = p.target.pixel_width ? hal::Clock::SteadyTimestampNs() : 0;
        p.CheckEgl(eglSwapBuffers(p.Display(), p.output));
        if (p.target.pixel_width) p.window->RecordPresent(present_start, hal::Clock::SteadyTimestampNs());
        if (p.did_present) p.did_present();
        restore();
        const bool current = p.window->Current(p.target);
        if (!current) Retire();
        return current;
    } catch (...) {
        restore();
        Retire();
        throw;
    }
#else
    static_cast<void>(source);
    static_cast<void>(overlay);
    return false;
#endif
}
}  // namespace ogplay::gles
