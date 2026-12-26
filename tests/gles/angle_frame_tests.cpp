#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <array>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <optional>
#include <mutex>
#include <thread>

#include "ogplay/gles/angle_frame.h"
#include "ogplay/base/perf_counters.h"
#include "ogplay/gles/dxt.h"
#include <random>
#include "ogplay/gles/private_buffers.h"
#include "ogplay/gles/angle_readback.h"
#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/hal/clock.h"

namespace {

#if defined(_WIN32)
constexpr ogplay::gles::AngleRenderer kNativeRenderer =
    ogplay::gles::AngleRenderer::d3d11;
#elif defined(__APPLE__)
constexpr ogplay::gles::AngleRenderer kNativeRenderer =
    ogplay::gles::AngleRenderer::metal;
#else
constexpr ogplay::gles::AngleRenderer kNativeRenderer =
    ogplay::gles::AngleRenderer::vulkan;
#endif

}  // namespace

namespace {

bool HasExtensionToken(const std::string& extensions, const std::string& name) {
    return (" " + extensions + " ").find(" " + name + " ") != std::string::npos;
}

void CheckExternalTextureBackend(const ogplay::gles::AngleBackend backend,
                                const bool require_import) {
    using namespace ogplay::gles;
    auto display = EglDisplayResources::Create(backend);
    auto surface = EglSurfaceResources::Create(display, 2, 2);
    auto frame = AngleFrame::CreateContext(display, 2);
    frame.BindSurfaces(surface, surface);
    const auto renderer = frame.GetString(0x1F01U);
    const bool external = HasExtensionToken(frame.GetString(0x1F03U),
                                            "GL_OES_EGL_image_external");
    MESSAGE("SurfaceTexture backend probe: renderer=" << renderer
            << " external=" << external);
    if (require_import) REQUIRE(external);

    const auto fragment = frame.CreateShader(0x8B30U);
    const std::string fragment_source =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float; uniform samplerExternalOES image;"
        "varying vec2 uv; void main(){gl_FragColor=texture2D(image,uv);}";
    frame.ShaderSource(fragment, {&fragment_source, 1});
    frame.CompileShader(fragment);
    const auto destination = frame.GenerateTextures(1);
    if (!external) {
        CHECK(frame.GetShaderParameter(fragment, 0x8B81U) == 0);
        CHECK_FALSE(frame.GetShaderInfoLog(fragment).empty());
        try {
            frame.BindTexture(0x8D65U, destination.front());
            FAIL("unpublished external target unexpectedly accepted");
        } catch (const GlesApiError& error) {
            CHECK(error.Code() == 0x0500U);
        }
        frame.DeleteTextures(destination);
        frame.DeleteShader(fragment);
        return;
    }
    INFO(frame.GetShaderInfoLog(fragment));
    REQUIRE(frame.GetShaderParameter(fragment, 0x8B81U) == 1);
    REQUIRE(HasExtensionToken(frame.GetString(0x1F03U), "GL_OES_EGL_image"));
    REQUIRE(HasExtensionToken(display->Extensions(), "EGL_KHR_gl_texture_2D_image"));

    const auto vertex = frame.CreateShader(0x8B31U);
    const std::string vertex_source =
        "attribute vec2 p; varying vec2 uv;"
        "void main(){gl_Position=vec4(p,0.,1.);uv=(p+1.)*.5;}";
    frame.ShaderSource(vertex, {&vertex_source, 1});
    frame.CompileShader(vertex);
    REQUIRE(frame.GetShaderParameter(vertex, 0x8B81U) == 1);
    const auto program = frame.CreateProgram();
    frame.AttachShader(program, vertex);
    frame.AttachShader(program, fragment);
    frame.LinkProgram(program);
    INFO(frame.GetProgramInfoLog(program));
    REQUIRE(frame.GetProgramParameter(program, 0x8B82U) == 1);
    const auto uniforms = frame.DiscoverUniformValueCounts(program);
    REQUIRE(uniforms.size() == 1U);
    CHECK(uniforms.front().location == frame.GetUniformLocation(program, "image"));
    CHECK(uniforms.front().value_count == 1U);
    frame.UseProgram(program);
    frame.Uniform1i(frame.GetUniformLocation(program, "image"), 0);
    const std::array<float, 6> triangle{-1, -1, 3, -1, -1, 3};
    const auto buffers = frame.GenerateBuffers(1);
    frame.BindBuffer(0x8892U, buffers.front());
    frame.BufferData(0x8892U, sizeof(triangle),
                     std::as_bytes(std::span(triangle)), 0x88E4U);
    const auto position = static_cast<std::uint32_t>(frame.GetAttribLocation(program, "p"));
    frame.VertexAttributePointer(position, 2, 0x1406U, false, 0, 0);
    frame.SetVertexAttributeEnabled(position, true);
    frame.ActiveTexture(0x84C0U);
    frame.BindTexture(0x8D65U, destination.front());
    for (const auto parameter : {0x2801U, 0x2800U})
        frame.TextureParameter(0x8D65U, parameter, 0x2600);
    for (const auto parameter : {0x2802U, 0x2803U})
        frame.TextureParameter(0x8D65U, parameter, 0x812F);
    frame.Viewport(0, 0, 2, 2);

    std::array<std::uint8_t, 16> rgba{
        255, 0, 0, 255, 0, 255, 0, 255,
        0, 0, 255, 255, 255, 255, 255, 255};
    for (const bool replace : {false, true}) {
        CAPTURE(replace);
        if (replace) for (auto& channel : rgba) channel ^= 0xFFU;
        const auto source = frame.GenerateTextures(1);
        frame.BindTexture(0x0DE1U, source.front());
        frame.TextureParameter(0x0DE1U, 0x2801U, 0x2600);
        frame.TextureImage2D(0x0DE1U, 0, 0x1908, 2, 2, 0, 0x1908U,
                            0x1401U, std::as_bytes(std::span(rgba)));
        const std::array<std::int32_t, 3> attributes{0x30D2, 1, 0x3038};
        const auto image = display->CreateImage(frame.NativeContext(), 0x30B1U,
                                                 source.front(), attributes);
        REQUIRE(image != 0);
        frame.BindTexture(0x8D65U, destination.front());
        try {
            frame.BindEglImage(0x8D65U, image, false);
        } catch (...) {
            display->DestroyImage(image);
            throw;
        }
        // The external sibling must retain image storage independently of
        // both the producer texture name and the EGLImage handle.
        display->DestroyImage(image);
        frame.DeleteTextures(source);
        frame.DrawArrays(0x0004U, 0, 3);
        const auto pixels = frame.ReadRgba8();
        REQUIRE(pixels.size() == rgba.size());
        for (std::size_t y = 0; y < 2; ++y)
            for (std::size_t x = 0; x < 2; ++x)
                for (std::size_t channel = 0; channel < 4; ++channel)
                    CHECK(pixels[(y * 2 + x) * 4 + channel] ==
                          rgba[((1 - y) * 2 + x) * 4 + channel]);
    }
    frame.DeleteTextures(destination);
    frame.DeleteBuffers(buffers);
    frame.DeleteProgram(program);
    frame.DeleteShader(vertex);
    frame.DeleteShader(fragment);
}

}  // namespace

TEST_CASE("SurfaceTexture native ANGLE external image sampling follows backend capability") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) {
        MESSAGE("native ANGLE unavailable; backend probe not executed");
        return;
    }
    CheckExternalTextureBackend({kNativeRenderer, ogplay::gles::AngleDevice::hardware}, false);
}

TEST_CASE("SurfaceTexture SwiftShader imports and replaces real external image pixels") {
#if OGPLAY_ANGLE_HAS_SWIFTSHADER
    REQUIRE(ogplay::gles::IsNativeAngleEglAvailable());
    CheckExternalTextureBackend({ogplay::gles::AngleRenderer::vulkan,
                                 ogplay::gles::AngleDevice::swiftshader}, true);
#else
    MESSAGE("SDK has no SwiftShader; external pixel probe not executed");
#endif
}

TEST_CASE("ANGLE bounded buffer read observes updates and preserves mappings and bindings") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    for (const int version : {2, 3}) {
        CAPTURE(version);
        auto frame = ogplay::gles::AngleFrame::CreatePbuffer(
            {kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 4, 4, version);
        const auto buffers = frame.GenerateBuffers(2);
        frame.BindBuffer(0x8892U, buffers[0]);
        frame.BindBuffer(0x8893U, buffers[1]);
        frame.BufferData(0x8893U, 16, std::nullopt, 0x88E4U);
        std::array<std::byte, 4> bytes{std::byte{3}, std::byte{1}, std::byte{9}, std::byte{2}};
        frame.BufferSubData(0x8893U, 5, bytes);
        CHECK(frame.ReadBufferRange(0x8893U, 5, 4) == std::vector<std::byte>(bytes.begin(), bytes.end()));
        bytes[2] = std::byte{7};
        frame.BufferSubData(0x8893U, 5, bytes);
        CHECK(frame.ReadBufferRange(0x8893U, 5, 4)[2] == std::byte{7});
        CHECK(frame.GetIntegers(0x8894U, 1)[0] == static_cast<std::int32_t>(buffers[0]));
        CHECK(frame.GetIntegers(0x8895U, 1)[0] == static_cast<std::int32_t>(buffers[1]));
        CHECK(frame.GetBufferParameter(0x8893U, 0x88BCU) == 0);
        CHECK_THROWS_AS(static_cast<void>(frame.ReadBufferRange(0x8893U, 15, 2)), ogplay::gles::GlesApiError);
        CHECK_THROWS_AS(static_cast<void>(frame.ReadBufferRange(0x8893U, UINT32_MAX, 1)), ogplay::gles::GlesApiError);
        auto* mapped = frame.MapBufferOes(0x8893U, 0x88B9U);
        REQUIRE(mapped != nullptr);
        mapped[7] = std::byte{8};
        CHECK_THROWS_AS(static_cast<void>(frame.ReadBufferRange(0x8893U, 5, 4)), ogplay::gles::GlesApiError);
        CHECK(frame.GetBufferParameter(0x8893U, 0x88BCU) != 0);
        REQUIRE(frame.UnmapBufferOes(0x8893U));
        CHECK(frame.ReadBufferRange(0x8893U, 5, 4)[2] == std::byte{8});
        frame.ReleaseCurrent();
        auto shared =
            ogplay::gles::AngleFrame::CreatePbuffer({kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 4, 4,
                                                    version, ogplay::gles::AngleFrame::ShareContext(frame));
        shared.BindBuffer(0x8893U, buffers[1]);
        bytes[2] = std::byte{6};
        shared.BufferSubData(0x8893U, 5, bytes);
        shared.ReleaseCurrent();
        frame.BindCurrentOnCallingThread();
        CHECK(frame.ReadBufferRange(0x8893U, 5, 4)[2] == std::byte{6});
        frame.DeleteBuffers(buffers);
    }
}

TEST_CASE("ANGLE frame clears and reads back an exact GLES2 pbuffer") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) {
        CHECK_THROWS_AS(ogplay::gles::AngleFrame::CreatePbuffer(
                            {kNativeRenderer,
                             ogplay::gles::AngleDevice::hardware}, 4, 3),
                        ogplay::gles::EglLifecycleError);
        return;
    }

    auto frame = ogplay::gles::AngleFrame::CreatePbuffer(
        {kNativeRenderer,
         ogplay::gles::AngleDevice::hardware}, 4, 3);
    frame.Viewport(0, 0, 4, 3);
    frame.ClearColor(0.25F, 0.5F, 0.75F, 1.0F);
    frame.ClearStencil(3);
    frame.DepthRange(0.25F, 0.75F);
    frame.LineWidth(1.0F);
    frame.PolygonOffset(1.0F, 2.0F);
    frame.StencilFunction(0x0202U, 2, 0x7FU);
    frame.StencilMask(0x3FU);
    frame.StencilOperation(0x1E00U, 0x1E01U, 0x1E02U);
    frame.Clear(0x00004000U);
    const auto depth_bits = frame.GetIntegers(0x0D56U, 1U);
    const auto stencil_bits = frame.GetIntegers(0x0D57U, 1U);
    constexpr std::uint32_t kExtensions = 0x1F03U;
    constexpr std::uint32_t kPackReverseRowOrderAngle = 0x93A4U;
    const auto has_reverse_pack = frame.GetString(kExtensions).find(
        "GL_ANGLE_pack_reverse_row_order") != std::string::npos;
    if (has_reverse_pack) frame.PixelStore(kPackReverseRowOrderAngle, 0);
    const auto pixels = frame.ReadRgba8();

    REQUIRE(depth_bits.size() == 1U);
    REQUIRE(stencil_bits.size() == 1U);
    CHECK(depth_bits.front() >= 24);
    CHECK(stencil_bits.front() >= 8);
    CHECK(frame.GetIntegers(0x0B91U, 1U).front() == 3);
    CHECK(frame.GetIntegers(0x0B92U, 1U).front() == 0x0202);
    CHECK(frame.GetIntegers(0x0B93U, 1U).front() == 0x7F);
    CHECK(frame.GetIntegers(0x0B98U, 1U).front() == 0x3F);
    CHECK(frame.GetIntegers(0x0B94U, 1U).front() == 0x1E00);
    CHECK(frame.GetIntegers(0x0B95U, 1U).front() == 0x1E01);
    CHECK(frame.GetIntegers(0x0B96U, 1U).front() == 0x1E02);
    REQUIRE(pixels.size() == 4U * 3U * 4U);
    for (std::size_t offset = 0; offset < pixels.size(); offset += 4U) {
        CHECK(pixels[offset] == doctest::Approx(64).epsilon(0.02));
        CHECK(pixels[offset + 1U] == doctest::Approx(128).epsilon(0.02));
        CHECK(pixels[offset + 2U] == doctest::Approx(191).epsilon(0.02));
        CHECK(pixels[offset + 3U] == 255);
    }
    CHECK(frame.Info().clear_count == 1);
    CHECK(frame.Info().readback_count == 1);
    if (has_reverse_pack) {
        const auto reverse_pack = frame.GetIntegers(kPackReverseRowOrderAngle, 1U);
        REQUIRE(reverse_pack.size() == 1U);
        CHECK(reverse_pack.front() == 0);
    }
}

TEST_CASE("ANGLE presentation readback preserves pack buffers state and top row") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    for (const int version : {2, 3}) {
        CAPTURE(version);
        auto frame = ogplay::gles::AngleFrame::CreatePbuffer(
            {kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 5, 3, version);
        const auto extensions = frame.GetString(0x1F03U);
        const bool has_pbo = version >= 3 ||
            extensions.find("GL_NV_pixel_buffer_object") != std::string::npos;
        const bool has_reverse = extensions.find("GL_ANGLE_pack_reverse_row_order") != std::string::npos;
        std::vector<std::uint32_t> buffers;
        const std::array<std::byte, 16> marker{std::byte{0x5a}, std::byte{0xa5}};
        if (has_pbo) {
            buffers = frame.GenerateBuffers(1);
            frame.BindBuffer(0x88EBU, buffers[0]);
            frame.BufferData(0x88EBU, 16, std::span<const std::byte>{marker}, 0x88E4U);
        }
        frame.PixelStore(0x0D05U, 8); // PACK_ALIGNMENT
        if (version >= 3) {
            frame.PixelStore(0x0D02U, 11); // PACK_ROW_LENGTH
            frame.PixelStore(0x0D03U, 2); // PACK_SKIP_ROWS
            frame.PixelStore(0x0D04U, 3); // PACK_SKIP_PIXELS
        }
        frame.ClearColor(0, 0, 1, 1);
        frame.Clear(0x4000U);
        frame.SetScissorEnabled(true);
        frame.Scissor(0, 2, 5, 1);
        frame.ClearColor(1, 0, 0, 1);
        frame.Clear(0x4000U);
        frame.SetScissorEnabled(false);
        for (const auto reverse : {0, 1}) {
            if (has_reverse) frame.PixelStore(0x93A4U, reverse);
            const auto pixels = frame.ReadRgba8();
            REQUIRE(pixels.size() == 60U);
            for (std::size_t y = 0; y < 3; ++y) {
                for (std::size_t x = 0; x < 5; ++x) {
                    const auto offset = (y * 5 + x) * 4;
                    CHECK(pixels[offset] == (y == 0 ? 255 : 0));
                    CHECK(pixels[offset + 1] == 0);
                    CHECK(pixels[offset + 2] == (y == 0 ? 0 : 255));
                    CHECK(pixels[offset + 3] == 255);
                }
            }
            CHECK(frame.GetIntegers(0x0D05U, 1).front() == 8);
            if (has_reverse) CHECK(frame.GetIntegers(0x93A4U, 1).front() == reverse);
            if (version >= 3) {
                CHECK(frame.GetIntegers(0x0D02U, 1).front() == 11);
                CHECK(frame.GetIntegers(0x0D03U, 1).front() == 2);
                CHECK(frame.GetIntegers(0x0D04U, 1).front() == 3);
            }
            if (has_pbo) {
                CHECK(frame.GetIntegers(0x88EDU, 1).front() == static_cast<std::int32_t>(buffers[0]));
                CHECK(frame.ReadBufferRange(0x88EBU, 0, 16) == std::vector<std::byte>(marker.begin(), marker.end()));
            }
        }
        frame.DeleteBuffers(buffers);
    }
}

namespace {

// RGB565 presentation: the GPU-converted RGBA8 read matches the guest-visible
// direct read for every 5/6-bit channel level, keeps the guest bindings, and
// the asynchronous pipeline publishes the same top-first pixels.
void CheckRgb565PresentationReadback(const ogplay::gles::AngleBackend backend) {
    using namespace ogplay::gles;
    auto display = EglDisplayResources::Create(backend);
    if (!display->SupportsRgb565Surface()) {
        MESSAGE("RGB565 surfaces unsupported; presentation conversion not executed");
        return;
    }
    constexpr std::uint32_t kWidth = 64, kHeight = 2;
    for (const int version : {2, 3}) {
        CAPTURE(version);
        auto surface = EglSurfaceResources::Create(display, kWidth, kHeight, 0x305CU, false, EglColorFormat::rgb565);
        std::optional<AngleFrame> created;
        try {
            created.emplace(AngleFrame::CreateContext(display, version, 0, EglColorFormat::rgb565));
        } catch (const EglLifecycleError&) {
            MESSAGE("backend has no RGB565 config for this client version");
            continue;
        }
        auto& frame = *created;
        frame.BindSurfaces(surface, surface);
        frame.SetScissorEnabled(true);
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            for (std::uint32_t y = 0; y < kHeight; ++y) {
                const auto level = (x + y * 17U) % 64U;
                frame.Scissor(static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), 1, 1);
                frame.ClearColor(static_cast<float>(level % 32U) / 31.0f, static_cast<float>(level) / 63.0f,
                                 static_cast<float>(31U - level % 32U) / 31.0f, 1.0f);
                frame.Clear(0x4000U);
            }
        }
        frame.Scissor(1, 0, 3, 1);  // guest scissor state survives the conversion blit
        frame.Finish();
        std::vector<std::byte> direct(kWidth * kHeight * 4U);
        frame.ReadPixels(0, 0, static_cast<std::int32_t>(kWidth), static_cast<std::int32_t>(kHeight), 0x1908U, 0x1401U,
                         direct);
        std::vector<std::uint8_t> expected(direct.size());
        for (std::uint32_t row = 0; row < kHeight; ++row)
            for (std::uint32_t byte = 0; byte < kWidth * 4U; ++byte)
                expected[row * kWidth * 4U + byte] =
                    static_cast<std::uint8_t>(direct[(kHeight - 1U - row) * kWidth * 4U + byte]);
        {
            const AngleFrame::PresentationReadScope scope(frame);
            if (!display->UsesPackedRgbFramebuffer()) CHECK(scope.Converted());
        }
        CHECK(frame.GetIntegers(0x8CA6U, 1).front() == 0);
        CHECK(frame.GetIntegers(0x0C10U, 4) == std::vector<std::int32_t>{1, 0, 3, 1});
        CHECK(frame.ReadRgba8() == expected);
        auto published = std::make_shared<std::promise<std::vector<std::uint8_t>>>();
        auto pipeline = AsyncAngleReadback::Create(
            frame, [published](std::vector<std::uint8_t> pixels) { published->set_value(std::move(pixels)); });
        if (!pipeline) continue;
        auto result = published->get_future();
        REQUIRE(pipeline->Enqueue(frame));
        REQUIRE(result.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        CHECK(result.get() == expected);
        pipeline->Stop();
        frame.ReleaseCurrent();
    }
}

}  // namespace

TEST_CASE("ANGLE RGB565 presentation converts on the GPU and matches the direct read") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    CheckRgb565PresentationReadback({kNativeRenderer, ogplay::gles::AngleDevice::hardware});
#if OGPLAY_ANGLE_HAS_SWIFTSHADER
    CheckRgb565PresentationReadback({ogplay::gles::AngleRenderer::vulkan, ogplay::gles::AngleDevice::swiftshader});
#endif
}

TEST_CASE("ANGLE uniform discovery accepts OES texture 3D samplers") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    auto frame = ogplay::gles::AngleFrame::CreatePbuffer(
        {kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 4, 3);
    if (frame.GetString(0x1F03U).find("GL_OES_texture_3D") ==
        std::string::npos) {
        return;
    }
    const auto vertex = frame.CreateShader(0x8B31U);
    const auto fragment = frame.CreateShader(0x8B30U);
    const std::string vertex_source =
        "attribute vec4 position; void main(){gl_Position=position;}";
    const std::string fragment_source =
        "#extension GL_OES_texture_3D : require\n"
        "precision mediump float; uniform lowp sampler3D texture; "
        "void main(){gl_FragColor=texture3D(texture,vec3(0.0));}";
    frame.ShaderSource(vertex, {&vertex_source, 1U});
    frame.ShaderSource(fragment, {&fragment_source, 1U});
    frame.CompileShader(vertex);
    frame.CompileShader(fragment);
    REQUIRE(frame.GetShaderParameter(vertex, 0x8B81U) != 0);
    INFO(frame.GetShaderInfoLog(fragment));
    REQUIRE(frame.GetShaderParameter(fragment, 0x8B81U) != 0);
    const auto program = frame.CreateProgram();
    frame.AttachShader(program, vertex);
    frame.AttachShader(program, fragment);
    frame.LinkProgram(program);
    REQUIRE(frame.GetProgramParameter(program, 0x8B82U) != 0);
    const auto uniforms = frame.DiscoverUniformValueCounts(program);
    REQUIRE(uniforms.size() == 1U);
    CHECK(uniforms.front().value_count == 1U);
    CHECK(uniforms.front().location ==
          frame.GetUniformLocation(program, "texture"));
}

TEST_CASE("ANGLE pbuffer contexts share resources but keep framebuffer content") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    const ogplay::gles::AngleBackend backend{
        kNativeRenderer, ogplay::gles::AngleDevice::hardware};
    auto first = ogplay::gles::AngleFrame::CreatePbuffer(backend, 4, 3);
    const auto textures = first.GenerateTextures(1U);
    REQUIRE(textures.size() == 1U);
    first.BindTexture(0x0DE1U, textures.front());
    first.ClearColor(1.0F, 0.0F, 0.0F, 1.0F);
    first.Clear(0x00004000U);
    first.ReleaseCurrent();

    auto second =
        ogplay::gles::AngleFrame::CreatePbuffer(backend, 2, 2, 2, ogplay::gles::AngleFrame::ShareContext(first));
    CHECK(second.IsTexture(textures.front()));
    second.ClearColor(0.0F, 1.0F, 0.0F, 1.0F);
    second.Clear(0x00004000U);
    const auto green = second.ReadRgba8();
    second.ReleaseCurrent();

    first.BindCurrentOnCallingThread();
    const auto red = first.ReadRgba8();
    REQUIRE(red.size() == 4U * 3U * 4U);
    REQUIRE(green.size() == 2U * 2U * 4U);
    for (std::size_t offset = 0; offset < red.size(); offset += 4U) {
        CHECK(red[offset] == 255U);
        CHECK(red[offset + 1U] == 0U);
    }
    for (std::size_t offset = 0; offset < green.size(); offset += 4U) {
        CHECK(green[offset] == 0U);
        CHECK(green[offset + 1U] == 255U);
    }
}

TEST_CASE("DXT sampled RGBA agrees with the CPU decoder and keeps supported uploads native") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    constexpr unsigned side = 256;
    auto frame = AngleFrame::CreatePbuffer({kNativeRenderer, AngleDevice::hardware}, side, side, 3);
    MESSAGE("DXT renderer " << frame.GetString(0x1f01));
    const auto vs = frame.CreateShader(0x8b31), fs = frame.CreateShader(0x8b30);
    const std::string vertex =
        "#version 300 es\nvoid main(){gl_Position=vec4(gl_VertexID==1?3.:-1.,gl_VertexID==2?3.:-1.,0.,1.);}";
    const std::string fragment =
        "#version 300 es\nprecision highp float;uniform highp sampler2D t;out vec4 c;void main(){c=texelFetch(t,ivec2(gl_FragCoord.xy),0);}";
    frame.ShaderSource(vs, {&vertex, 1});
    frame.ShaderSource(fs, {&fragment, 1});
    frame.CompileShader(vs);
    frame.CompileShader(fs);
    const auto program = frame.CreateProgram();
    frame.AttachShader(program, vs);
    frame.AttachShader(program, fs);
    frame.LinkProgram(program);
    REQUIRE(frame.GetProgramParameter(program, 0x8b82) == 1);
    frame.UseProgram(program);
    frame.Viewport(0, 0, side, side);
    frame.BindTexture(0x0de1, frame.GenerateTextures(1).front());
    frame.TextureParameter(0x0de1, 0x2801, 0x2600);
    std::mt19937 random(19507);
    for (const auto format : {kDxt1Rgb, kDxt1Rgba, kDxt3, kDxt5}) {
        CAPTURE(format);
        const bool native =
            std::ranges::binary_search(frame.TextureCapabilities().native_formats, static_cast<std::int32_t>(format));
        std::vector<std::byte> blocks(DxtImageBytes(side, side, format));
        for (auto& b : blocks)
            b = static_cast<std::byte>(random());
        std::vector<std::uint32_t> decoded(side * side);
        DecodeDxtRgba8(side, side, format, blocks, decoded);
        constexpr auto counter = static_cast<std::size_t>(ogplay::base::PerfCounter::dxt_decodes);
        const auto start = ogplay::base::PerfSnapshot()[counter];
        frame.CompressedTextureImage2D(0x0de1, 0, format, side, side, 0, blocks);
        frame.DrawArrays(4, 0, 3);
        const auto pixels = frame.ReadRgba8();
        REQUIRE(pixels.size() == side * side * 4);
        CHECK(ogplay::base::PerfSnapshot()[counter] - start == (native ? 0U : 1U));
        int rgb = 0, alpha = 0;
        unsigned mismatches = 0;
        const unsigned step = format <= kDxt1Rgba ? 8U : 16U;
        for (unsigned j = 0; j < side * side; ++j) {
            const auto x = j % side, y = side - 1 - j / side;
            const auto color = decoded[y * side + x];
            const auto* block = blocks.data() + ((y / 4) * (side / 4) + x / 4) * step;
            const auto* colors = block + step - 8;
            const auto byte = [](std::byte b) { return std::to_integer<unsigned>(b); };
            const unsigned a = byte(colors[0]) + 256 * byte(colors[1]), b = byte(colors[2]) + 256 * byte(colors[3]);
            const auto code = (byte(colors[4 + y % 4]) >> (2 * (x % 4))) & 3U;
            for (unsigned c = 0; c < 4; ++c) {
                const int actual = pixels[4 * j + c];
                const int expected = static_cast<int>((color >> (8 * c)) & 255);
                const int delta = std::abs(expected - actual);
                if (!delta) continue;
                auto& worst = c == 3 ? alpha : rgb;
                worst = std::max(worst, delta);
                // D3D11.3 19.5.2: absolute error plus 3% of the channel endpoint
                // separation. Allow UNORM8 quantization on readback. No tolerance
                // for explicit alpha, BC1 transparency, or a decoded RGBA8 upload.
                int tolerance = 0;
                if (native && c < 3 && !(format <= kDxt1Rgba && a <= b && code == 3)) {
                    const unsigned shift = c == 0 ? 11U : c == 1 ? 5U : 0U;
                    const unsigned mask = c == 1 ? 63U : 31U;
                    const auto component = [&](unsigned endpoint) {
                        return static_cast<int>(((endpoint >> shift) & mask) * 255 / mask);
                    };
                    tolerance = 1;
                    if (code >= 2) tolerance += (3 * std::abs(component(a) - component(b)) + 99) / 100;
                }
                if (native && c == 3 && format == kDxt5) {
                    const int u = static_cast<int>(byte(block[0])), v = static_cast<int>(byte(block[1]));
                    const auto bit = 3 * (4 * (y % 4) + x % 4);
                    const auto index = ((byte(block[2 + bit / 8]) | (byte(block[3 + bit / 8]) << 8)) >> (bit % 8)) & 7U;
                    if (index >= 2 && (u > v || index < 6)) tolerance = 1 + (3 * std::abs(u - v) + 99) / 100;
                }
                if (delta > tolerance) ++mismatches;
            }
        }
        MESSAGE("format=" << format << " native=" << native << " max RGB=" << rgb << " max alpha=" << alpha
                          << " out of tolerance=" << mismatches);
        CHECK(mismatches == 0);
    }
}

namespace {
void CheckDxt1Sampling(const ogplay::gles::AngleBackend backend) {
    using namespace ogplay::gles;
    constexpr unsigned tex = 0xde1, swizzleR = 0x8e42, swizzleA = 0x8e45, alpha = 0x1906, red = 0x1903;
    // Alternate red and selector 3. A linear sample across the center sees half of each.
    const std::array<std::uint8_t, 8> pattern{0, 0, 0, 0xf8, 0xdd, 0xdd, 0xdd, 0xdd};
    const auto block = std::as_bytes(std::span(pattern));
    auto first = AngleFrame::CreatePbuffer(backend, 1, 1, 2);
    const auto name = first.GenerateTextures(1).front();
    first.BindTexture(tex, name);
    first.TextureParameter(tex, 0x2801, 0x2601);
    first.CompressedTextureImage2D(tex, 0, kDxt1Rgb, 4, 4, 0, block);
    first.ReleaseCurrent();
    auto frame = AngleFrame::CreatePbuffer(backend, 1, 1, 3, AngleFrame::ShareContext(first));
    frame.BindTexture(tex, name);
    const auto sampler = [&](const std::string& type, const std::string& coord) {
        const auto vs = frame.CreateShader(0x8b31), fs = frame.CreateShader(0x8b30);
        const std::string vertex =
            "#version 300 es\nvoid main(){gl_Position=vec4(gl_VertexID==1?3.:-1.,gl_VertexID==2?3.:-1.,0.,1.);}";
        const std::string fragment = "#version 300 es\nprecision highp float;uniform highp sampler" + type +
                                     " t;out vec4 c;void main(){c=texture(t," + coord + ");}";
        frame.ShaderSource(vs, {&vertex, 1});
        frame.ShaderSource(fs, {&fragment, 1});
        frame.CompileShader(vs);
        frame.CompileShader(fs);
        const auto program = frame.CreateProgram();
        frame.AttachShader(program, vs);
        frame.AttachShader(program, fs);
        frame.LinkProgram(program);
        REQUIRE(frame.GetProgramParameter(program, 0x8b82) == 1);
        frame.UseProgram(program);
    };
    const auto sample = [&](int r, int a, int g = 0) {
        frame.DrawArrays(4, 0, 3);
        const auto pixel = frame.ReadRgba8();
        REQUIRE(pixel.size() == 4);
        CHECK(std::abs(pixel[0] - r) <= (r == 128 ? 1 : 0));
        CHECK(std::abs(pixel[1] - g) <= (g == 128 ? 1 : 0));
        CHECK(std::abs(pixel[3] - a) <= (a == 128 ? 1 : 0));
    };
    sampler("2D", "vec2(.5)");
    CHECK(frame.GetTextureParameterInteger(tex, swizzleA) == alpha);
    sample(128, 255);
    frame.TextureParameterFloat(tex, swizzleR, alpha);
    frame.TextureParameter(tex, swizzleA, red);
    CHECK(frame.GetTextureParameterFloat(tex, swizzleR) == alpha);
    sample(255, 128);
    frame.TextureParameter(tex, swizzleA, alpha);
    frame.TextureParameter(tex, swizzleA, 1);  // Explicit ONE must outlive the implicit override.
    frame.CompressedTextureImage2D(tex, 0, kDxt1Rgba, 4, 4, 0, block);
    sample(128, 255);
    frame.TextureParameter(tex, swizzleR, red);
    frame.TextureParameter(tex, swizzleA, alpha);
    sample(128, 128);
    const std::array<std::uint8_t, 8> green{0, 0, 0xe0, 7, 0xdd, 0xdd, 0xdd, 0xdd};
    const auto other = std::as_bytes(std::span(green));
    const auto& formats = frame.TextureCapabilities().native_formats;
    const bool native = std::ranges::binary_search(formats, static_cast<int>(kDxt1Rgb)) &&
                        std::ranges::binary_search(formats, static_cast<int>(kDxt1Rgba));
    MESSAGE("DXT1 mip renderer " << frame.GetString(0x1f01) << " native=" << native);
    constexpr auto counter = static_cast<std::size_t>(ogplay::base::PerfCounter::dxt_decodes);
    const auto before = ogplay::base::PerfSnapshot()[counter];
    // With a non-mipmapped filter the base can be sampled independently.
    for (auto low : {kDxt1Rgb, kDxt1Rgba}) {
        for (auto high : {kDxt1Rgb, kDxt1Rgba}) {
            CAPTURE(low);
            CAPTURE(high);
            frame.CompressedTextureImage2D(tex, 0, low, 4, 4, 0, block);
            frame.CompressedTextureImage2D(tex, 1, high, 2, 2, 0, other);
            for (int base : {0, 1, 0, 1, 0}) {
                CAPTURE(base);
                frame.TextureParameter(tex, 0x813c, base);
                sample(base ? 0 : 128, (base ? high : low) == kDxt1Rgb ? 255 : 128, base ? 128 : 0);
                CHECK(frame.GetTextureParameterInteger(tex, swizzleA) == alpha);
            }
            if (native && low != high) {
                // A sampler requiring a full chain must still see an incomplete texture.
                std::array<std::uint32_t, 1> id{};
                frame.InvokeGles3Names(32, id);
                frame.TextureParameter(tex, 0x813d, 1);
                static_cast<void>(frame.InvokeGles3Scalar(4, std::array<unsigned, 2>{0, id[0]}));
                frame.ActiveTexture(0x84c1);
                sample(0, 255);
                CHECK(frame.GetIntegers(0x84e0, 1)[0] == 0x84c1);
                frame.ActiveTexture(0x84c0);
                CHECK(frame.GetIntegers(0x8069, 1)[0] == static_cast<int>(name));
                frame.TextureParameter(tex, 0x813d, 0);
                sample(128, low == kDxt1Rgb ? 255 : 128);
                frame.TextureParameter(tex, 0x813d, 1000);
                frame.InvokeGles3Names(18, id);
                sample(128, low == kDxt1Rgb ? 255 : 128);
            }
        }
    }
    if (native) CHECK(ogplay::base::PerfSnapshot()[counter] == before);

    const auto pbo = frame.GenerateBuffers(1).front();
    frame.BindBuffer(0x88ec, pbo);
    std::array<std::byte, 16> data{};
    std::copy(block.begin(), block.end(), data.begin() + 8);
    frame.BufferData(0x88ec, 16, std::span<const std::byte>(data), 0x88e4);
    using Op = AngleFrame::PixelBufferOperation;
    frame.TransferPixelBuffer(Op::compressed2d, std::array<unsigned, 8>{tex, 0, kDxt1Rgb, 4, 4, 0, 8, 8});
    sample(128, 255);
    CHECK_THROWS_AS(frame.TextureParameter(tex, swizzleA, 0xdead), GlesApiError);
    CHECK(frame.GetTextureParameterInteger(tex, swizzleA) == alpha);
    sample(128, 255);
    frame.TransferPixelBuffer(Op::compressed_sub2d, std::array<unsigned, 9>{tex, 0, 0, 0, 4, 4, kDxt1Rgb, 8, 0});
    sample(0, 255);
    CHECK(frame.BoundBuffer(0x88ec) == pbo);
    frame.BindBuffer(0x88ec, 0);
    const std::array<std::byte, 4> clear{};
    frame.TextureImage2D(tex, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, clear);
    sample(0, 0);

    frame.BindTexture(tex, frame.GenerateTextures(1).front());
    frame.TextureParameter(tex, 0x2801, 0x2601);
    static_cast<void>(frame.InvokeGles3Scalar(77, std::array<unsigned, 5>{tex, 2, kDxt1Rgb, 4, 4}));
    frame.CompressedTextureSubImage2D(tex, 1, 0, 0, 2, 2, kDxt1Rgb, block);
    frame.TextureParameter(tex, 0x813c, 1);
    sample(128, 255);

    constexpr unsigned array = 0x8c1a, cube = 0x8513;
    frame.BindTexture(array, frame.GenerateTextures(1).front());
    frame.TextureParameter(array, 0x2801, 0x2601);
    static_cast<void>(frame.InvokeGles3Scalar(78, std::array<unsigned, 6>{array, 2, kDxt1Rgb, 4, 4, 2}));
    frame.InvokeGles3Bytes(14, std::array<unsigned, 11>{array, 0, 0, 0, 1, 4, 4, 1, kDxt1Rgb, 8, 0}, block);
    sampler("2DArray", "vec3(.5,.5,1.)");
    sample(128, 255);
    frame.BindBuffer(0x88ec, pbo);
    frame.TransferPixelBuffer(Op::compressed_sub3d,
                              std::array<unsigned, 11>{array, 1, 0, 0, 1, 2, 2, 1, kDxt1Rgb, 8, 8});
    CHECK(frame.BoundBuffer(0x88ec) == pbo);
    frame.BindBuffer(0x88ec, 0);
    frame.TextureParameter(array, 0x813c, 1);
    sample(128, 255);
    frame.BindTexture(cube, frame.GenerateTextures(1).front());
    frame.TextureParameter(cube, 0x2801, 0x2601);
    for (unsigned face = 0x8515; face <= 0x851a; ++face)
        frame.CompressedTextureImage2D(face, 0, kDxt1Rgb, 4, 4, 0, block);
    sampler("Cube", "vec3(0.,0.,-1.)");
    sample(128, 255);
    if (backend.renderer == AngleRenderer::vulkan && native) {
        frame.CompressedTextureImage2D(0x851a, 0, kDxt1Rgba, 4, 4, 0, other);
        sample(0, 255);
        for (unsigned face = 0x8515; face <= 0x851a; ++face)
            frame.CompressedTextureImage2D(face, 1, kDxt1Rgba, 2, 2, 0, other);
        frame.CompressedTextureImage2D(0x851a, 0, kDxt1Rgb, 4, 4, 0, block);
        frame.TextureParameterFloat(cube, 0x813c, 1);
        sample(0, 128, 128);
        frame.TextureParameterFloat(cube, 0x813c, 0);
        sample(128, 255);
        frame.BindTexture(array, frame.GenerateTextures(1).front());
        frame.TextureParameter(array, 0x2801, 0x2601);
        frame.InvokeGles3Bytes(13, std::array<unsigned, 9>{array, 0, kDxt1Rgba, 4, 4, 1, 0, 8, 0}, other);
        frame.BindBuffer(0x88ec, pbo);
        frame.TransferPixelBuffer(Op::compressed3d, std::array<unsigned, 9>{array, 1, kDxt1Rgb, 2, 2, 1, 0, 8, 8});
        frame.BindBuffer(0x88ec, 0);
        sampler("2DArray", "vec3(.5,.5,0.)");
        sample(0, 128, 128);
        frame.TextureParameter(array, 0x813c, 1);
        sample(128, 255);
        frame.TextureParameter(array, 0x813c, 0);
        sample(0, 128, 128);
        CHECK(ogplay::base::PerfSnapshot()[counter] == before);
    }
    CHECK(frame.GetError() == 0);
}
}  // namespace

TEST_CASE("DXT1 RGB stays opaque with filtering, guest swizzles, shared redefinition and PBO updates") {
    if (ogplay::gles::IsNativeAngleEglAvailable())
        CheckDxt1Sampling({kNativeRenderer, ogplay::gles::AngleDevice::hardware});
}

#if defined(_WIN32)
TEST_CASE("DXT1 Vulkan preserves RGB and RGBA mips across base level switches") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    try {
        CheckDxt1Sampling({AngleRenderer::vulkan, AngleDevice::hardware});
    } catch (const EglLifecycleError& e) {
        if (e.Operation() != EglOperation::initialize && e.Operation() != EglOperation::get_platform_display) throw;
        MESSAGE("Hardware Vulkan display unavailable, EGL error " << e.NativeError());
    }
}
#endif

TEST_CASE("ATC fallback samples real textures and preserves PBO and unpack state") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    for (const int version : {2, 3}) {
        CAPTURE(version);
        auto frame = ogplay::gles::AngleFrame::CreatePbuffer(
            {kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 4, 4, version);
        std::array<std::byte, 16> block{};
        std::fill_n(block.begin(), 8, std::byte{0x88});
        block[9] = std::byte{0x7c}; // Uniform red, explicit alpha = 136.
        const auto tex = frame.GenerateTextures(1).front();
        frame.BindTexture(0x0de1, tex);
        frame.TextureParameter(0x0de1, 0x2801, 0x2600);
        frame.TextureParameter(0x0de1, 0x2800, 0x2600);
        frame.PixelStore(0x0cf5, 8);
        frame.CompressedTextureImage2D(0x0de1, 0, 0x8c93, 4, 4, 0, block);
        frame.CompressedTextureImage2D(0x0de1, 1, 0x8c93, 2, 2, 0, block);
        CHECK(frame.GetIntegers(0x0cf5, 1).front() == 8);
        if (version == 3) {
            const auto pbo = frame.GenerateBuffers(1).front();
            frame.BindBuffer(0x88ec, pbo);
            std::array<std::byte, 32> storage{};
            std::copy(block.begin(), block.end(), storage.begin() + 16);
            frame.BufferData(0x88ec, static_cast<std::uint32_t>(storage.size()), std::span<const std::byte>(storage), 0x88e4);
            frame.PixelStore(0x0cf2, 9);
            frame.PixelStore(0x0cf4, 3);
            const std::array<std::uint32_t, 8> args{0x0de1,0,0x8c93,4,4,0,16,16};
            frame.TransferPixelBuffer(ogplay::gles::AngleFrame::PixelBufferOperation::compressed2d, args);
            CHECK(frame.BoundBuffer(0x88ec) == pbo);
            CHECK(frame.GetIntegers(0x0cf2,1).front() == 9);
            CHECK(frame.GetIntegers(0x0cf4,1).front() == 3);
            CHECK(frame.GetIntegers(0x0cf5,1).front() == 8);
            auto invalid = args;invalid[7]=24;
            CHECK_THROWS_AS(frame.TransferPixelBuffer(ogplay::gles::AngleFrame::PixelBufferOperation::compressed2d, invalid), ogplay::gles::GlesApiError);
            CHECK(frame.BoundBuffer(0x88ec) == pbo);
        }
        const auto vs = frame.CreateShader(0x8b31), fs = frame.CreateShader(0x8b30);
        const std::string vsrc = "attribute vec2 p;void main(){gl_Position=vec4(p,0.,1.);}";
        const std::string fsrc = "precision mediump float;uniform sampler2D t;void main(){gl_FragColor=texture2D(t,vec2(.5));}";
        frame.ShaderSource(vs, {&vsrc,1});frame.ShaderSource(fs,{&fsrc,1});
        frame.CompileShader(vs);frame.CompileShader(fs);
        const auto program = frame.CreateProgram();frame.AttachShader(program,vs);frame.AttachShader(program,fs);
        frame.LinkProgram(program);REQUIRE(frame.GetProgramParameter(program,0x8b82)==1);
        frame.UseProgram(program);frame.Uniform1i(frame.GetUniformLocation(program,"t"),0);
        const std::array<float,6> triangle{-1,-1,3,-1,-1,3};
        const auto vbo = frame.GenerateBuffers(1).front();frame.BindBuffer(0x8892,vbo);
        frame.BufferData(0x8892,sizeof(triangle),std::as_bytes(std::span(triangle)),0x88e4);
        const auto attrib = static_cast<std::uint32_t>(frame.GetAttribLocation(program,"p"));
        frame.VertexAttributePointer(attrib,2,0x1406,false,0,0);frame.SetVertexAttributeEnabled(attrib,true);
        frame.Viewport(0,0,4,4);frame.DrawArrays(4,0,3);
        const auto pixels = frame.ReadRgba8();
        REQUIRE(pixels.size()==64);
        for(std::size_t i=0;i<pixels.size();i+=4) {
            CHECK(pixels[i]==255);CHECK(pixels[i+1]==0);CHECK(pixels[i+2]==0);CHECK(pixels[i+3]==136);
        }
        if (version == 3) frame.BindBuffer(0x88ec,0);
        const auto cube = frame.GenerateTextures(1).front();
        frame.BindTexture(0x8513,cube);
        for(std::uint32_t face=0x8515;face<=0x851a;++face)
            frame.CompressedTextureImage2D(face,0,0x8c93,4,4,0,block);
        CHECK(frame.GetError()==0U);
        frame.BindTexture(0x0de1,tex);
        const auto formats = frame.CompressedTextureFormats();
        CHECK(frame.GetIntegers(0x86a2,1).front()==static_cast<std::int32_t>(formats.size()));
        CHECK(frame.StateQueryCount(0x86a3)==formats.size());
        CHECK(frame.GetIntegers(0x86a3,formats.size())==formats);
        for(const auto format : {0x8c92,0x8c93,0x87ee})
            CHECK(std::count(formats.begin(),formats.end(),format)==1);
        CHECK(frame.GetString(0x1f03).find("GL_AMD_compressed_ATC_texture")!=std::string::npos);
        CHECK_THROWS_AS(frame.CompressedTextureImage2D(0x0de1,0,0x8c93,4,4,0,std::span(block).first(15)),ogplay::gles::GlesApiError);
        CHECK_THROWS_AS(frame.CompressedTextureImage2D(0x0de1,0,0x8c93,4,4,1,block),ogplay::gles::GlesApiError);
        try { frame.CompressedTextureSubImage2D(0x0de1,0,0,0,4,4,0x8c93,block);FAIL("ATC subimage succeeded"); }
        catch(const ogplay::gles::GlesApiError& error) { CHECK(error.Code()==0x0502); }
    }
}

TEST_CASE("ANGLE ES2 async presentation allocates compatible pack buffer storage") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    auto frame =
        ogplay::gles::AngleFrame::CreatePbuffer({kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 5, 3, 2);
    std::promise<std::vector<std::uint8_t>> captured;
    auto ready = captured.get_future();
    auto pipeline =
        ogplay::gles::AsyncAngleReadback::Create(frame, [&](auto pixels) { captured.set_value(std::move(pixels)); });
    if (kNativeRenderer == ogplay::gles::AngleRenderer::d3d11) {
        CHECK_FALSE(pipeline);
        return;
    }
    REQUIRE(pipeline);
    frame.ClearColor(0, 1, 0, 1);
    frame.Clear(0x4000U);
    CHECK(pipeline->Enqueue(frame));
    REQUIRE(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    const auto pixels = ready.get();
    REQUIRE(pixels.size() == 5 * 3 * 4);
    CHECK(pixels[0] == 0);
    CHECK(pixels[1] == 255);
    CHECK(pixels[2] == 0);
    CHECK(pixels[3] == 255);
    pipeline->Stop();
    pipeline->RethrowFailure();
}

TEST_CASE("ANGLE async readback preserves pack state and current pixels while collector is blocked") {
    if (!ogplay::gles::IsNativeAngleEglAvailable()) return;
    for (const int version : {2, 3}) {
        CAPTURE(version);
        auto frame = ogplay::gles::AngleFrame::CreatePbuffer(
            {kNativeRenderer, ogplay::gles::AngleDevice::hardware}, 5, 3, version);
        struct Capture {
            std::mutex mutex;
            std::condition_variable changed;
            std::vector<std::vector<std::uint8_t>> frames;
            bool blocked{}, released{}, second_done{};
        } capture;
        auto pipeline = ogplay::gles::AsyncAngleReadback::Create(frame, [&](auto pixels) {
            std::unique_lock lock(capture.mutex);
            capture.frames.push_back(std::move(pixels));
            if (capture.frames.size() == 1) {
                capture.blocked = true;
                capture.changed.notify_all();
                capture.changed.wait(lock, [&] { return capture.released; });
            }
            capture.changed.notify_all();
        });
        if (kNativeRenderer == ogplay::gles::AngleRenderer::d3d11) {
            CHECK(pipeline == nullptr);
            continue;
        }
        REQUIRE(pipeline != nullptr);
        struct Release {
            Capture& capture;
            ~Release() { std::scoped_lock lock(capture.mutex); capture.released = true; capture.changed.notify_all(); }
        } release{capture};
        CHECK(frame.IsCurrentOnCallingThread());
        const auto buffers = frame.GenerateBuffers(1);
        frame.BindBuffer(0x88EBU, buffers[0]);
        const std::array<std::byte, 16> marker{std::byte{0x5a}, std::byte{0xa5}};
        frame.BufferData(0x88EBU, 16, std::span<const std::byte>{marker}, 0x88E4U);
        frame.PixelStore(0x0D05U, 8);
        if (version >= 3) {
            frame.PixelStore(0x0D02U, 11);
            frame.PixelStore(0x0D03U, 2);
            frame.PixelStore(0x0D04U, 3);
        }
        frame.ClearColor(0, 0, 1, 1);
        frame.Clear(0x4000U);
        frame.SetScissorEnabled(true);
        frame.Scissor(0, 2, 5, 1);
        frame.ClearColor(1, 0, 0, 1);
        frame.Clear(0x4000U);
        frame.SetScissorEnabled(false);
        const auto expected = frame.ReadRgba8();
        REQUIRE(pipeline->Enqueue(frame));
        {
            std::unique_lock lock(capture.mutex);
            REQUIRE(capture.changed.wait_for(lock, std::chrono::seconds(3), [&] { return capture.blocked; }));
        }
        frame.ClearColor(0, 1, 0, 1);
        frame.Clear(0x4000U);
        // A watchdog only prevents a regression from hanging the suite. The
        // assertion observes the blocked collector, not elapsed performance.
        std::jthread watchdog([&] {
            std::unique_lock lock(capture.mutex);
            if (!capture.changed.wait_for(lock, std::chrono::seconds(3), [&] { return capture.second_done; })) {
                capture.released = true;
                capture.changed.notify_all();
            }
        });
        REQUIRE(pipeline->Enqueue(frame));
        {
            std::scoped_lock lock(capture.mutex);
            CHECK_FALSE(capture.released);
            capture.second_done = true;
            capture.changed.notify_all();
        }
        watchdog.join();
        CHECK(frame.GetIntegers(0x88EDU, 1).front() == static_cast<std::int32_t>(buffers[0]));
        CHECK(frame.GetIntegers(0x0D05U, 1).front() == 8);
        if (version >= 3) {
            CHECK(frame.GetIntegers(0x0D02U, 1).front() == 11);
            CHECK(frame.GetIntegers(0x0D03U, 1).front() == 2);
            CHECK(frame.GetIntegers(0x0D04U, 1).front() == 3);
        }
        CHECK(frame.ReadBufferRange(0x88EBU, 0, 16) == std::vector<std::byte>(marker.begin(), marker.end()));
        const auto current = frame.ReadRgba8();
        CHECK(current[0] == 0);
        CHECK(current[1] == 255);
        CHECK(current[2] == 0);
        {
            std::unique_lock lock(capture.mutex);
            capture.released = true;
            capture.changed.notify_all();
            REQUIRE(capture.changed.wait_for(lock, std::chrono::seconds(3), [&] { return capture.frames.size() == 2; }));
            CHECK(capture.frames[0] == expected);
            CHECK(capture.frames[1] == current);
        }
        pipeline->Stop();
        pipeline->RethrowFailure();
        CHECK_FALSE(pipeline->Enqueue(frame));
        frame.DeleteBuffers(buffers);
    }
}

TEST_CASE("RGB565 D24S8 surface preserves depth and stencil across unshared contexts") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    auto display=EglDisplayResources::Create({kNativeRenderer,AngleDevice::hardware});
#if defined(_WIN32) || defined(__APPLE__)
    REQUIRE(display->SupportsRgb565Surface());
    REQUIRE(display->ConfigAttribute(0x3025,EglColorFormat::rgb565)==24);
    REQUIRE(display->ConfigAttribute(0x3026,EglColorFormat::rgb565)==8);
#else
    if (!display->SupportsRgb565Surface() || display->ConfigAttribute(0x3025,EglColorFormat::rgb565)<24 ||
        display->ConfigAttribute(0x3026,EglColorFormat::rgb565)<8) return;
#endif
    auto surface=EglSurfaceResources::Create(display,2,2,0x305CU,false,EglColorFormat::rgb565);
    auto first=AngleFrame::CreateContext(display,2,0,EglColorFormat::rgb565);
    first.BindSurfaces(surface,surface);
    CHECK(first.GetIntegers(0x0D56,1)[0]==24); CHECK(first.GetIntegers(0x0D57,1)[0]==8);
    first.ClearColor(0,0,0,1); first.ClearDepth(.25F); first.ClearStencil(7); first.Clear(0x4500);
    auto second=AngleFrame::CreateContext(display,2,0,EglColorFormat::rgb565);
    second.BindSurfaces(surface,surface);
    second.Viewport(0,0,2,2);
    const auto vertex=second.CreateShader(0x8B31), fragment=second.CreateShader(0x8B30);
    const std::string vs="attribute vec2 p; void main(){gl_Position=vec4(p,0.0,1.0);}";
    const std::string fs="precision mediump float; void main(){gl_FragColor=vec4(1.0,0.0,0.0,1.0);}";
    second.ShaderSource(vertex,{&vs,1}); second.CompileShader(vertex);
    second.ShaderSource(fragment,{&fs,1}); second.CompileShader(fragment);
    REQUIRE(second.GetShaderParameter(vertex,0x8B81)!=0); REQUIRE(second.GetShaderParameter(fragment,0x8B81)!=0);
    const auto program=second.CreateProgram(); second.AttachShader(program,vertex); second.AttachShader(program,fragment);
    second.BindAttribLocation(program,0,"p"); second.LinkProgram(program);
    REQUIRE(second.GetProgramParameter(program,0x8B82)!=0); second.UseProgram(program);
    const std::array triangle{-1.F,-1.F,3.F,-1.F,-1.F,3.F};
    const auto buffer=second.GenerateBuffers(1).front(); second.BindBuffer(0x8892,buffer);
    second.BufferData(0x8892,static_cast<std::uint32_t>(sizeof(triangle)),std::as_bytes(std::span(triangle)),0x88E4);
    second.VertexAttributePointer(0,2,0x1406,false,0,0); second.SetVertexAttributeEnabled(0,true);
    second.SetCapability(0x0B71,true); second.SetCapability(0x0B90,true);
    second.DepthFunction(0x0201); second.StencilFunction(0x0202,7,255);
    second.DrawArrays(4,0,3); CHECK(second.ReadRgba8()[0]==0); // .5 fails stored .25 depth.
    second.DepthFunction(0x0207); second.DrawArrays(4,0,3); CHECK(second.ReadRgba8()[0]==255); // Stored stencil is 7.
    second.ClearColor(0,0,0,1); second.Clear(0x4000);
    second.StencilFunction(0x0202,3,255); second.DrawArrays(4,0,3); CHECK(second.ReadRgba8()[0]==0);
    second.SetCapability(0x0B71,false); second.SetCapability(0x0B90,false);
    second.DeleteBuffers(std::array{buffer}); second.DeleteProgram(program); second.DeleteShader(vertex); second.DeleteShader(fragment);
    first.ReleaseCurrent(); second.ReleaseCurrent();
}

#if defined(__APPLE__)
TEST_CASE("Metal packed RGB565 starts black on empty swaps and preserves partial draws") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    auto display = EglDisplayResources::Create({AngleRenderer::metal, AngleDevice::hardware});
    REQUIRE(display->UsesPackedRgbFramebuffer());
    constexpr auto format = EglColorFormat::rgb565;
    const auto new_surface = [&] { return EglSurfaceResources::Create(display, 3, 3, 0x305CU, false, format); };
    std::vector<std::uint8_t> black(3 * 3 * 4);
    for (std::size_t i = 3; i < black.size(); i += 4)
        black[i] = 255;
    auto partial = black;
    partial[4 * 4] = 255;  // Red center pixel.

    REQUIRE(display->MultisampleCount(format) == 4U);
    for (const auto samples : {0U, 4U}) {
        CAPTURE(samples);
        auto frame = AngleFrame::CreateContext(display, 2, {}, format, {}, samples);
        auto surface = new_surface();
        frame.BindSurfaces(surface, surface);
        for (int i = 0; i < 2; ++i) {
            frame.ResolveMultisample();
            surface->SwapBuffers();
            CHECK(frame.ReadRgba8() == black);
        }

        frame.SetScissorEnabled(true);
        frame.Scissor(1, 1, 1, 1);
        frame.ClearColor(1, 0, 0, 1);
        frame.Clear(0x4000U);
        frame.ResolveMultisample();
        surface->SwapBuffers();
        CHECK(frame.ReadRgba8() == partial);
        frame.ReleaseCurrent();

        // A separate context imports the resolved image without reinitializing it.
        auto reader = AngleFrame::CreateContext(display, 2, {}, format);
        reader.BindSurfaces(surface, surface);
        CHECK(reader.ReadRgba8() == partial);
        reader.ReleaseCurrent();
        frame.BindSurfaces(surface, surface);
        CHECK(frame.ReadRgba8() == partial);

        // Fresh storage must be fully cleared even with guest scissor and write masks active.
        frame.ColorMask(false, true, false, true);
        auto replacement = new_surface();
        frame.BindSurfaces(replacement, replacement);
        CHECK(frame.ReadRgba8() == black);
        CHECK(frame.GetIntegers(0x0C11U, 1).front() == 1);
        CHECK(frame.GetBooleans(0x0C23U, 4) == std::vector<std::uint8_t>{0, 1, 0, 1});
        CHECK(frame.GetFloats(0x0C22U, 4) == std::vector<float>{1, 0, 0, 1});
        frame.BindSurfaces(surface, surface);
        CHECK(frame.ReadRgba8() == partial);
        frame.ReleaseCurrent();
    }
}
#endif

TEST_CASE("BND53 RGB565 uses real storage across contexts and isolates framebuffer names") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    auto display=EglDisplayResources::Create({kNativeRenderer,AngleDevice::hardware});
#if defined(__APPLE__)
    REQUIRE(display->SupportsRgb565Surface());
#else
    if (!display->SupportsRgb565Surface()) return;
#endif
    auto a=EglSurfaceResources::Create(display,4,2,0x305CU,false,EglColorFormat::rgb565);
    auto b=EglSurfaceResources::Create(display,4,2,0x305CU,false,EglColorFormat::rgb565);
    auto first=AngleFrame::CreateContext(display,2,0,EglColorFormat::rgb565);
    first.BindSurfaces(a,a);
    for (const auto [p,value]:{std::pair{0x0D52U,5},std::pair{0x0D53U,6},std::pair{0x0D54U,5},std::pair{0x0D55U,0}})
        CHECK(first.GetIntegers(p,1)[0]==value);
    first.ClearColor(.1f,.2f,.3f,.2f);first.Clear(0x4000U);first.Finish();
    auto pixels=first.ReadRgba8();
    CHECK(static_cast<int>(pixels[0])>=24);CHECK(static_cast<int>(pixels[0])<=25);
    CHECK(static_cast<int>(pixels[1])>=49);CHECK(static_cast<int>(pixels[1])<=53);
    CHECK(static_cast<int>(pixels[2])>=74);CHECK(static_cast<int>(pixels[2])<=75);
    CHECK(static_cast<int>(pixels[3])==255);
    CHECK(first.GetIntegers(0x8CA6U,1)[0]==0);
    if (display->UsesPackedRgbFramebuffer()) {
        auto incompatible=EglSurfaceResources::Create(display,4,2);
        CHECK_THROWS_AS(first.BindSurfaces(incompatible,incompatible),GlesApiError);
        CHECK(first.IsCurrentOnCallingThread());
        CHECK(first.ReadRgba8()==pixels);
        CHECK(first.GetIntegers(0x8CA6U,1)[0]==0);
    }
    auto names=first.GenerateFramebuffers(1);
    CHECK_FALSE(first.IsFramebuffer(names[0]));
    first.BindFramebuffer(0x8D40U,names[0]);CHECK(first.IsFramebuffer(names[0]));
    CHECK(first.GetIntegers(0x8CA6U,1)[0]==static_cast<int>(names[0]));
    first.DeleteFramebuffers(names);
    CHECK(first.GetIntegers(0x8CA6U,1)[0]==0);
    CHECK(first.CheckFramebufferStatus(0x8D40U)==0x8CD5U);
    CHECK_THROWS_AS(first.FramebufferRenderbuffer(0x8D40U,0x8CE0U,0x8D41U,0),GlesApiError);
    auto second=AngleFrame::CreateContext(display,2,0,EglColorFormat::rgb565);
    second.BindSurfaces(b,a);
    second.ClearColor(1,0,0,.1f);second.Clear(0x4000U);second.Finish();
    CHECK(second.ReadRgba8()==pixels); // Default read and draw surfaces are independent.
    second.BindSurfaces(b,b);auto red=second.ReadRgba8();
    CHECK(static_cast<int>(red[0])==255);CHECK(static_cast<int>(red[1])==0);
    first.BindSurfaces(b,b);CHECK(first.ReadRgba8()==red); // An unshared context sees the same surface.
    first.ReleaseCurrent();second.ReleaseCurrent();
}

TEST_CASE("multisampled default framebuffers antialias and resolve to the single sample surface") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    auto display = EglDisplayResources::Create({kNativeRenderer, AngleDevice::hardware});
    for (const auto format : {EglColorFormat::rgba8888, EglColorFormat::rgb888, EglColorFormat::rgb565}) {
        CAPTURE(static_cast<int>(format));
        const auto samples = display->MultisampleCount(format);
#if defined(__APPLE__)
        REQUIRE(samples == 4U);
#else
        if (samples == 0U) continue;
#endif
        CHECK_THROWS_AS(
            static_cast<void>(AngleFrame::CreateContext(display, 3, 0, format, CompressedTextureFamily::all, samples)),
            EglLifecycleError);
        CHECK_THROWS_AS(static_cast<void>(AngleFrame::CreateContext(display, 2, 0, format, CompressedTextureFamily::all,
                                                                    samples + 1U)),
                        EglLifecycleError);
        constexpr std::uint32_t kSize = 32;
        auto surface = EglSurfaceResources::Create(display, kSize, kSize, 0x305CU, false, format);
        auto other = EglSurfaceResources::Create(display, 8, 8, 0x305CU, false, format);
        auto frame = AngleFrame::CreateContext(display, 2, 0, format, CompressedTextureFamily::all, samples);
        frame.BindSurfaces(surface, surface);
        CHECK(frame.GetIntegers(0x80A9U, 1)[0] == 4);  // GL_SAMPLES
        CHECK(frame.GetIntegers(0x80A8U, 1)[0] == 1);  // GL_SAMPLE_BUFFERS
        CHECK(frame.GetIntegers(0x0D55U, 1)[0] == (format == EglColorFormat::rgba8888 ? 8 : 0));
        CHECK(frame.GetIntegers(0x0D52U, 1)[0] == (format == EglColorFormat::rgb565 ? 5 : 8));
        CHECK(frame.GetIntegers(0x0D56U, 1)[0] == display->ConfigAttribute(0x3025U, format));
        CHECK(frame.GetIntegers(0x8CA6U, 1)[0] == 0);
        CHECK(frame.CheckFramebufferStatus(0x8D40U) == 0x8CD5U);
        CHECK_THROWS_AS(frame.FramebufferRenderbuffer(0x8D40U, 0x8CE0U, 0x8D41U, 0), GlesApiError);

        const auto vertex = frame.CreateShader(0x8B31U), fragment = frame.CreateShader(0x8B30U);
        const std::string vs = "attribute vec3 p; void main(){gl_Position=vec4(p,1.0);}";
        const std::string fs = "precision mediump float; void main(){gl_FragColor=vec4(1.0);}";
        frame.ShaderSource(vertex, {&vs, 1});
        frame.CompileShader(vertex);
        frame.ShaderSource(fragment, {&fs, 1});
        frame.CompileShader(fragment);
        const auto program = frame.CreateProgram();
        frame.AttachShader(program, vertex);
        frame.AttachShader(program, fragment);
        frame.BindAttribLocation(program, 0, "p");
        frame.LinkProgram(program);
        REQUIRE(frame.GetProgramParameter(program, 0x8B82U) != 0);
        frame.UseProgram(program);
        // A shallow diagonal: every row crosses the edge inside some pixel.
        const std::array triangle{-1.F, -1.F, 0.F, 1.F, -.37F, 0.F, -1.F, .91F, 0.F};
        const auto buffer = frame.GenerateBuffers(1).front();
        frame.BindBuffer(0x8892U, buffer);
        frame.BufferData(0x8892U, sizeof(triangle), std::as_bytes(std::span(triangle)), 0x88E4U);
        frame.VertexAttributePointer(0, 3, 0x1406U, false, 0, 0);
        frame.SetVertexAttributeEnabled(0, true);
        frame.Viewport(0, 0, kSize, kSize);
        frame.SetCapability(0x0BD0U, false);  // GL_DITHER
        frame.SetCapability(0x0B71U, true);
        frame.ClearColor(0, 0, 0, 1);
        frame.ClearDepth(1.F);
        frame.Clear(0x4500U);
        frame.DrawArrays(4, 0, 3);
        const auto pixels = frame.ReadRgba8();
        std::size_t black{}, white{}, partial{};
        for (std::size_t i = 0; i < pixels.size(); i += 4)
            ++(pixels[i] == 0 ? black : pixels[i] >= 248 ? white : partial);
        CHECK(black > 0);
        CHECK(white > 0);
        CHECK(partial >= kSize / 2);

        // Depth belongs to the multisampled target.
        if (display->ConfigAttribute(0x3025U, format) > 0) {
            frame.ClearColor(0, 0, 0, 1);
            frame.ClearDepth(.25F);
            frame.Clear(0x4500U);
            frame.DrawArrays(4, 0, 3);
            CHECK(std::ranges::all_of(frame.ReadRgba8(), [](const auto value) { return value == 0 || value == 255; }));
            frame.ClearDepth(1.F);
        }
        // The scissor limits drawing but not the resolve, and stays enabled.
        frame.Clear(0x4500U);
        frame.SetScissorEnabled(true);
        frame.Scissor(0, 0, 1, 1);
        frame.DrawArrays(4, 0, 3);
        auto scissored = frame.ReadRgba8();
        CHECK(std::ranges::count_if(scissored, [](const auto value) { return value > 0; }) >= 1);
        CHECK(frame.GetIntegers(0x0C11U, 1)[0] == 1);
        frame.Clear(0x4000U);
        frame.SetScissorEnabled(false);

        // Guest framebuffers stay separate, and the default image survives surface changes.
        frame.Clear(0x4500U);
        frame.DrawArrays(4, 0, 3);
        const auto names = frame.GenerateFramebuffers(1);
        frame.BindFramebuffer(0x8D40U, names[0]);
        CHECK(frame.GetIntegers(0x8CA6U, 1)[0] == static_cast<int>(names[0]));
        frame.DeleteFramebuffers(names);
        CHECK(frame.GetIntegers(0x80A9U, 1)[0] == 4);
        CHECK(frame.ReadRgba8() == pixels);
        frame.BindSurfaces(other, other);
        frame.ClearColor(1, 0, 0, 1);
        frame.Clear(0x4500U);
        frame.BindSurfaces(surface, surface);
        CHECK(frame.ReadRgba8() == pixels);
        // Separate read surface: the other surface was published on the switch.
        frame.BindSurfaces(surface, other);
        std::array<std::byte, 4> red{};
        frame.ReadPixels(1, 1, 1, 1, 0x1908U, 0x1401U, red);
        CHECK(red[0] == std::byte{255});
        CHECK(red[1] == std::byte{0});
        frame.BindSurfaces(surface, surface);
        frame.ReleaseCurrent();

        // Another context of the format sees the resolved image.
        auto reader = AngleFrame::CreateContext(display, 2, 0, format);
        reader.BindSurfaces(surface, surface);
        CHECK(reader.GetIntegers(0x80A9U, 1)[0] == 0);
        CHECK(reader.ReadRgba8() == pixels);
        reader.ReleaseCurrent();
        frame.BindSurfaces(surface, surface);
        other.reset();
        frame.BindSurfaces(surface, surface);
        frame.DeleteBuffers(std::array{buffer});
        frame.DeleteProgram(program);
        frame.DeleteShader(vertex);
        frame.DeleteShader(fragment);
        frame.ReleaseCurrent();
    }
}

TEST_CASE("BND54 compressed policy preserves reported GLES3 core formats") {
    using namespace ogplay::gles;
    const std::array<std::int32_t, 5> native{0x9270, 0x9278, 0x9278, 0x83f0, 0x8c00};
    const auto atc = BuildCompressedTextureCapabilities(native, CompressedTextureFamily::atc, 3);
    CHECK(std::count(atc.formats.begin(), atc.formats.end(), 0x9270) == 1);
    CHECK(std::count(atc.formats.begin(), atc.formats.end(), 0x9278) == 1);
    CHECK(std::count(atc.formats.begin(), atc.formats.end(), 0x9279) == 0);
    CHECK(std::count(atc.formats.begin(), atc.formats.end(), 0x83f0) == 0);
    CHECK(std::count(atc.formats.begin(), atc.formats.end(), 0x8c00) == 0);
    const auto all = BuildCompressedTextureCapabilities(native, CompressedTextureFamily::all, 3);
    CHECK(std::count(all.formats.begin(), all.formats.end(), 0x83f0) == 1);
    CHECK(std::count(all.formats.begin(), all.formats.end(), 0x8c00) == 1);
}

TEST_CASE("S3TC family announces DXT names to every context with native or software decoding") {
    using namespace ogplay::gles;
    using Family = CompressedTextureFamily;
    const std::array<std::int32_t, 6> native{0x83f0, 0x83f1, 0x83f2, 0x83f3, 0x8c00, 0x9278};
    const auto has = [](const auto& extensions, const std::string_view extension) {
        return std::ranges::count(extensions, extension) == 1;
    };
    const auto s3tc = BuildCompressedTextureCapabilities(native, Family::s3tc, 2);
    for (const auto* extensions : {&s3tc.extensions, &s3tc.gles1_extensions}) {
        CHECK(has(*extensions, kEtc1Extension));
        CHECK(has(*extensions, kDxt1Extension));
        CHECK(has(*extensions, kS3tcExtension));
        CHECK_FALSE(has(*extensions, kPvrtcExtension));
        CHECK_FALSE(has(*extensions, kAtcExtension));
    }
    for (const auto format : {0x83f0, 0x83f1, 0x83f2, 0x83f3})
        CHECK(std::ranges::count(s3tc.formats, format) == 1);
    for (const auto format : {0x8c00, 0x8c92, 0x9278})
        CHECK(std::ranges::count(s3tc.formats, format) == 0);
    // The other families keep S3TC out of their announcements.
    for (const auto family : {Family::all, Family::atc, Family::pvrtc})
        CHECK_FALSE(has(BuildCompressedTextureCapabilities(native, family, 2).extensions, kS3tcExtension));
    // Missing formats are filled independently, leaving the native set intact.
    const auto partial = BuildCompressedTextureCapabilities(std::span(native).first(2), Family::s3tc, 2);
    CHECK(has(partial.extensions, kDxt1Extension));
    CHECK(has(partial.extensions, kS3tcExtension));
    CHECK(partial.native_formats.size() == 2);
    const auto software = BuildCompressedTextureCapabilities({}, Family::s3tc, 3);
    CHECK(software.native_formats.empty());
    CHECK(has(software.extensions, kDxt1Extension));
    CHECK(has(software.extensions, kS3tcExtension));
    for (const auto format : {0x83f0, 0x83f1, 0x83f2, 0x83f3}) {
        CHECK(std::ranges::count(software.software_formats, format) == 1);
        CHECK(std::ranges::count(software.formats, format) == 1);
    }
}

TEST_CASE("BND54 ASTC is announced only when declared and completely backed") {
    using namespace ogplay::gles;
    using Family = CompressedTextureFamily;
    std::vector<std::int32_t> native{0x83f0};
    for (std::int32_t index = 0; index < 14; ++index) {
        native.push_back(0x93b0 + index);
        native.push_back(0x93d0 + index);
    }
    const auto announced = [](const CompressedTextureCapabilities& value, const std::string_view extension) {
        return std::ranges::count(value.extensions, extension) == 1;
    };
    const auto astc_formats = [](const CompressedTextureCapabilities& value) {
        return std::ranges::count_if(value.formats, [](const auto format) {
            return (format >= 0x93b0 && format <= 0x93bd) || (format >= 0x93d0 && format <= 0x93dd);
        });
    };
    for (const auto family : {Family::all, Family::atc, Family::pvrtc}) {
        CAPTURE(CompressedTextureFamilyName(family));
        const auto plain = BuildCompressedTextureCapabilities(native, family, 2);
        const auto declared = BuildCompressedTextureCapabilities(native, {family, true}, 2);
        CHECK_FALSE(announced(plain, kAstcLdrExtension));
        CHECK(astc_formats(plain) == (family == Family::all ? 28 : 0));
        CHECK(announced(declared, kAstcLdrExtension));
        CHECK(astc_formats(declared) == 28);
        // The declaration leaves the vendor families alone.
        for (const auto extension : {kEtc1Extension, kAtcExtension, kPvrtcExtension})
            CHECK(announced(declared, extension) == announced(plain, extension));
        CHECK(std::ranges::count(declared.formats, 0x83f0) == (family == Family::all ? 1 : 0));
    }
    native.pop_back();
    CHECK_FALSE(announced(BuildCompressedTextureCapabilities(native, {Family::all, true}, 2), kAstcLdrExtension));
    CHECK_FALSE(announced(BuildCompressedTextureCapabilities({}, {Family::all, true}, 3), kAstcLdrExtension));
}

TEST_CASE("ANGLE private buffers reserve high names and recycle after deletion") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) {
        MESSAGE("ANGLE unavailable");
        return;
    }
    auto frame = AngleFrame::CreatePbuffer({kNativeRenderer, AngleDevice::hardware}, 5, 3, 2);
    frame.BindBuffer(0x8892U, 1U);
    const auto names = frame.GeneratePrivateBuffers(2, 0x8892U);
    REQUIRE(names.size() == 2);
    CHECK(names[0] != names[1]);
    for (const auto name : names) {
        CHECK(IsPrivateBufferName(name));
        CHECK(frame.IsBuffer(name));
    }
    CHECK(frame.GetIntegers(0x8894U, 1).front() == 1);
    const auto guest = frame.GenerateBuffers(4);
    for (const auto name : guest)
        CHECK_FALSE(IsPrivateBufferName(name));
    frame.DeletePrivateBuffers(names);
    for (const auto name : names)
        CHECK_FALSE(frame.IsBuffer(name));
    const auto reused = frame.GeneratePrivateBuffers(2, 0x8893U);
    CHECK(std::is_permutation(names.begin(), names.end(), reused.begin(), reused.end()));
    CHECK(frame.GetIntegers(0x8895U, 1).front() == 0);
    frame.DeletePrivateBuffers(reused);
    // A recycled name may already exist in the current share group. Never steal it.
    frame.BindBuffer(0x8892U, reused.back());
    frame.BufferData(0x8892U, 12, std::nullopt, 0x88E4U);
    const auto skipped = frame.GeneratePrivateBuffers(1, 0x8892U);
    CHECK(skipped.front() != reused.back());
    CHECK(frame.GetBufferParameter(0x8892U, 0x8764U) == 12);
    frame.DeletePrivateBuffers(skipped);
    frame.DeleteBuffers(guest);
    frame.DeleteBuffers({&reused.back(), 1});
}

TEST_CASE("ANGLE async private buffers survive guest implicit low buffer names") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) {
        MESSAGE("ANGLE unavailable");
        return;
    }
    auto frame = AngleFrame::CreatePbuffer({kNativeRenderer, AngleDevice::hardware}, 5, 3, 2);
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::uint8_t> captured;
    auto pipeline = AsyncAngleReadback::Create(frame, [&](auto pixels) {
        std::scoped_lock lock(mutex);
        captured = std::move(pixels);
        changed.notify_all();
    });
    if (!pipeline) {
        MESSAGE("Metal PBO/map/fence async readback unavailable; regression skipped");
        return;
    }
    for (const auto name : {1U, 2U}) {
        frame.BindBuffer(0x8892U, name);
        frame.BufferData(0x8892U, 12, std::nullopt, 0x88E4U);
    }
    const auto generated = frame.GenerateBuffers(2);
    for (const auto name : generated)
        CHECK_FALSE(IsPrivateBufferName(name));
    frame.ClearColor(0, 1, 0, 1);
    frame.Clear(0x4000U);
    REQUIRE(pipeline->Enqueue(frame));
    {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(3), [&] { return !captured.empty(); }));
        CHECK(captured.size() == 5 * 3 * 4);
        CHECK(captured[0] == 0);
        CHECK(captured[1] == 255);
        CHECK(captured[2] == 0);
    }
    pipeline->Stop();
    CHECK_NOTHROW(pipeline->RethrowFailure());
    const std::array low{1U, 2U};
    frame.DeleteBuffers(low);
    frame.DeleteBuffers(generated);
}

TEST_CASE("GPU present unshared host context hides all presenter object types") {
    using namespace ogplay::gles;
    if (!IsNativeAngleEglAvailable()) return;
    auto display = EglDisplayResources::Create({kNativeRenderer, AngleDevice::hardware});
    auto pixels = EglSurfaceResources::Create(display, 4, 4);
    auto guest = AngleFrame::CreateContext(display, 2);
    guest.BindSurfaces(pixels, pixels);
    guest.ClearColor(0.25F, 0.5F, 0.75F, 1);
    guest.Clear(0x4000);
    const auto expected = guest.ReadRgba8();
    auto host = AngleFrame::CreateContext(display, 2);
    auto scratch = EglSurfaceResources::Create(display, 4, 4);
    host.BindSurfaces(scratch, scratch);
    const auto texture = host.GenerateTextures(1).front();
    host.BindTexture(0x0DE1, texture);
    const auto framebuffer = host.GenerateFramebuffers(1).front();
    host.BindFramebuffer(0x8D40, framebuffer);
    const auto renderbuffer = host.GenerateRenderbuffers(1).front();
    host.BindRenderbuffer(0x8D41, renderbuffer);
    const auto shader = host.CreateShader(0x8B31), program = host.CreateProgram();
    guest.BindSurfaces(pixels, pixels);
    CHECK_FALSE(guest.IsTexture(texture));
    CHECK_FALSE(guest.IsFramebuffer(framebuffer));
    CHECK_FALSE(guest.IsRenderbuffer(renderbuffer));
    CHECK_FALSE(guest.IsShader(shader));
    CHECK_FALSE(guest.IsProgram(program));
    CHECK(guest.ReadRgba8() == expected);
}

TEST_CASE("GPU present window display preserves Metal window and texture-bindable pbuffer support") {
    using namespace ogplay::gles;
    if (kNativeRenderer != AngleRenderer::metal) return;
    if (!IsNativeAngleEglAvailable()) return;
    auto display = EglDisplayResources::Create({kNativeRenderer, AngleDevice::hardware}, {}, EglDisplayMode::window);
    CHECK(display->WindowCapable());
    auto surface = EglSurfaceResources::Create(display, 8, 4);
    CHECK(surface->TextureBindable());
    auto frame = AngleFrame::CreateContext(display, 2);
    frame.BindSurfaces(surface, surface);
    CHECK(frame.DisplayMode() == EglDisplayMode::window);
    frame.ClearColor(0.25F, 0.5F, 0.75F, 1);
    frame.Clear(0x4000);
    CHECK(frame.ReadRgba8().size() == 8 * 4 * 4);
}
