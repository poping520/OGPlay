#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/dxt.h"
#include "ogplay/gles/atc.h"
#include "ogplay/gles/paletted.h"
#include <algorithm>
#include <array>

#include <limits>
#include <stdexcept>
#include <string_view>

#if OGPLAY_HAS_ANGLE
#include <GLES2/gl2.h>
#endif

namespace ogplay::gles {
namespace {

[[nodiscard]] bool HasExtensionToken(const std::string_view extensions, const std::string_view token) {
    std::size_t offset{};
    while (offset < extensions.size()) {
        const auto end = extensions.find(' ', offset);
        const auto candidate =
            extensions.substr(offset, end == std::string_view::npos ? extensions.size() - offset : end - offset);
        if (candidate == token) return true;
        if (end == std::string_view::npos) break;
        offset = end + 1U;
    }
    return false;
}

}  // namespace

void AngleFrame::SetCapability(const std::uint32_t capability, const bool enabled) {
#if OGPLAY_HAS_ANGLE
    if (enabled)
        glEnable(capability);
    else
        glDisable(capability);
    RequireNoError(enabled ? "glEnable" : "glDisable");
#else
    static_cast<void>(capability);
    static_cast<void>(enabled);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BlendFunction(const std::uint32_t source, const std::uint32_t destination) {
#if OGPLAY_HAS_ANGLE
    glBlendFunc(source, destination);
    RequireNoError("glBlendFunc");
#else
    static_cast<void>(source);
    static_cast<void>(destination);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BlendColor(const float red, const float green, const float blue, const float alpha) {
#if OGPLAY_HAS_ANGLE
    glBlendColor(red, green, blue, alpha);
    RequireNoError("glBlendColor");
#else
    static_cast<void>(red);
    static_cast<void>(green);
    static_cast<void>(blue);
    static_cast<void>(alpha);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BlendEquation(const std::uint32_t mode) {
#if OGPLAY_HAS_ANGLE
    glBlendEquation(mode);
    RequireNoError("glBlendEquation");
#else
    static_cast<void>(mode);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BlendEquationSeparate(const std::uint32_t rgb, const std::uint32_t alpha) {
#if OGPLAY_HAS_ANGLE
    glBlendEquationSeparate(rgb, alpha);
    RequireNoError("glBlendEquationSeparate");
#else
    static_cast<void>(rgb);
    static_cast<void>(alpha);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::BlendFunctionSeparate(const std::uint32_t source_rgb, const std::uint32_t destination_rgb,
                                       const std::uint32_t source_alpha, const std::uint32_t destination_alpha) {
#if OGPLAY_HAS_ANGLE
    glBlendFuncSeparate(source_rgb, destination_rgb, source_alpha, destination_alpha);
    RequireNoError("glBlendFuncSeparate");
#else
    static_cast<void>(source_rgb);
    static_cast<void>(destination_rgb);
    static_cast<void>(source_alpha);
    static_cast<void>(destination_alpha);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ColorMask(const bool red, const bool green, const bool blue, const bool alpha) {
#if OGPLAY_HAS_ANGLE
    glColorMask(red ? GL_TRUE : GL_FALSE, green ? GL_TRUE : GL_FALSE, blue ? GL_TRUE : GL_FALSE,
                alpha ? GL_TRUE : GL_FALSE);
    RequireNoError("glColorMask");
#else
    static_cast<void>(red);
    static_cast<void>(green);
    static_cast<void>(blue);
    static_cast<void>(alpha);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::ClearStencil(const std::int32_t value) {
#if OGPLAY_HAS_ANGLE
    glClearStencil(value);
    RequireNoError("glClearStencil");
#else
    static_cast<void>(value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::CullFace(const std::uint32_t mode) {
#if OGPLAY_HAS_ANGLE
    glCullFace(mode);
    RequireNoError("glCullFace");
#else
    static_cast<void>(mode);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DepthFunction(const std::uint32_t function) {
#if OGPLAY_HAS_ANGLE
    glDepthFunc(function);
    RequireNoError("glDepthFunc");
#else
    static_cast<void>(function);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DepthMask(const bool enabled) {
#if OGPLAY_HAS_ANGLE
    glDepthMask(enabled ? GL_TRUE : GL_FALSE);
    RequireNoError("glDepthMask");
#else
    static_cast<void>(enabled);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::DepthRange(const float near_value, const float far_value) {
#if OGPLAY_HAS_ANGLE
    glDepthRangef(near_value, far_value);
    RequireNoError("glDepthRangef");
#else
    static_cast<void>(near_value);
    static_cast<void>(far_value);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Finish() {
#if OGPLAY_HAS_ANGLE
    glFinish();
    RequireNoError("glFinish");
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::FrontFace(const std::uint32_t mode) {
#if OGPLAY_HAS_ANGLE
    glFrontFace(mode);
    RequireNoError("glFrontFace");
#else
    static_cast<void>(mode);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Hint(const std::uint32_t target, const std::uint32_t mode) {
#if OGPLAY_HAS_ANGLE
    glHint(target, mode);
    RequireNoError("glHint");
#else
    static_cast<void>(target);
    static_cast<void>(mode);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::LineWidth(const float width) {
#if OGPLAY_HAS_ANGLE
    glLineWidth(width);
    RequireNoError("glLineWidth");
#else
    static_cast<void>(width);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::PolygonOffset(const float factor, const float units) {
#if OGPLAY_HAS_ANGLE
    glPolygonOffset(factor, units);
    RequireNoError("glPolygonOffset");
#else
    static_cast<void>(factor);
    static_cast<void>(units);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::SampleCoverage(const float value, const bool invert) {
#if OGPLAY_HAS_ANGLE
    glSampleCoverage(value, invert ? GL_TRUE : GL_FALSE);
    RequireNoError("glSampleCoverage");
#else
    static_cast<void>(value);
    static_cast<void>(invert);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::StencilFunction(const std::uint32_t function, const std::int32_t reference, const std::uint32_t mask) {
#if OGPLAY_HAS_ANGLE
    glStencilFunc(function, reference, mask);
    RequireNoError("glStencilFunc");
#else
    static_cast<void>(function);
    static_cast<void>(reference);
    static_cast<void>(mask);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::StencilFunctionSeparate(const std::uint32_t face, const std::uint32_t function,
                                         const std::int32_t reference, const std::uint32_t mask) {
#if OGPLAY_HAS_ANGLE
    glStencilFuncSeparate(face, function, reference, mask);
    RequireNoError("glStencilFuncSeparate");
#else
    static_cast<void>(face);
    static_cast<void>(function);
    static_cast<void>(reference);
    static_cast<void>(mask);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::StencilMask(const std::uint32_t mask) {
#if OGPLAY_HAS_ANGLE
    glStencilMask(mask);
    RequireNoError("glStencilMask");
#else
    static_cast<void>(mask);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::StencilMaskSeparate(const std::uint32_t face, const std::uint32_t mask) {
#if OGPLAY_HAS_ANGLE
    glStencilMaskSeparate(face, mask);
    RequireNoError("glStencilMaskSeparate");
#else
    static_cast<void>(face);
    static_cast<void>(mask);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::StencilOperation(const std::uint32_t stencil_fail, const std::uint32_t depth_fail,
                                  const std::uint32_t depth_pass) {
#if OGPLAY_HAS_ANGLE
    glStencilOp(stencil_fail, depth_fail, depth_pass);
    RequireNoError("glStencilOp");
#else
    static_cast<void>(stencil_fail);
    static_cast<void>(depth_fail);
    static_cast<void>(depth_pass);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::StencilOperationSeparate(const std::uint32_t face, const std::uint32_t stencil_fail,
                                          const std::uint32_t depth_fail, const std::uint32_t depth_pass) {
#if OGPLAY_HAS_ANGLE
    glStencilOpSeparate(face, stencil_fail, depth_fail, depth_pass);
    RequireNoError("glStencilOpSeparate");
#else
    static_cast<void>(face);
    static_cast<void>(stencil_fail);
    static_cast<void>(depth_fail);
    static_cast<void>(depth_pass);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

void AngleFrame::Flush() {
#if OGPLAY_HAS_ANGLE
    glFlush();
    RequireNoError("glFlush");
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::size_t AngleFrame::StateQueryCount(const std::uint32_t pname) {
    switch (pname) {
    case 0x0B70U:
    case 0x0D3AU:
    case 0x846DU:
    case 0x846EU: return 2U;
    case 0x0BA2U:
    case 0x0C10U:
    case 0x0C22U:
    case 0x0C23U:
    case 0x8005U: return 4U;
    case 0x86A3U:
    case 0x8DF8U:
    case 0x87FFU: {
        const auto count = GetIntegers(pname == 0x86A3U ? 0x86A2U : pname == 0x8DF8U ? 0x8DF9U : 0x87FEU, 1U).front();
        if (count < 0 || count > 16384) throw std::length_error("GLES query shape exceeds limit");
        return static_cast<std::size_t>(count);
    }
    default: return 1U;
    }
}

CompressedTextureCapabilities BuildCompressedTextureCapabilities(const std::span<const std::int32_t> native_formats,
                                                                 const CompressedTexturePolicy policy,
                                                                 const int client_version) {
    using Family = CompressedTextureFamily;
    if (policy.family != Family::all && policy.family != Family::atc && policy.family != Family::pvrtc &&
        policy.family != Family::s3tc)
        throw std::invalid_argument("invalid compressed texture family");
    const auto serves = [&policy](const Family vendor) {
        return policy.family == Family::all || policy.family == vendor;
    };

    struct FormatRange final {
        std::int32_t first, last;
    };

    enum class Announced { all, gles1, gles2 };

    // One row per announceable extension: whether the policy selects it, whether a
    // software decoder backs every format, which guest contexts (GLES1, or GLES2 and
    // later) read its name, and the formats the extension promises.
    struct ExtensionRow final {
        std::string_view extension;
        bool selected, decoded;
        Announced announced;
        std::array<FormatRange, 2> formats;

        [[nodiscard]] bool Contains(const std::int32_t format) const {
            return std::ranges::any_of(
                formats, [format](const auto& range) { return format >= range.first && format <= range.last; });
        }
    };

    constexpr std::int32_t etc1 = 0x8d64;
    const std::array rows{
        ExtensionRow{kEtc1Extension, true, true, Announced::all, {{{etc1, etc1}, {etc1, etc1}}}},
        ExtensionRow{
            kPvrtcExtension, serves(Family::pvrtc), true, Announced::all, {{{0x8c00, 0x8c03}, {0x8c00, 0x8c03}}}},
        ExtensionRow{kAtcExtension,
                     serves(Family::atc),
                     true,
                     Announced::all,
                     {{{kAtcRgb, kAtcRgbaExplicit}, {kAtcRgbaInterpolated, kAtcRgbaInterpolated}}}},
        // Keep the extension names exclusive to the selected family, even with software decoding.
        ExtensionRow{kDxt1Extension,
                     policy.family == Family::s3tc,
                     true,
                     Announced::all,
                     {{{kDxt1Rgb, kDxt1Rgba}, {kDxt1Rgb, kDxt1Rgba}}}},
        ExtensionRow{kS3tcExtension,
                     policy.family == Family::s3tc,
                     true,
                     Announced::all,
                     {{{kDxt1Rgb, kDxt5}, {kDxt1Rgb, kDxt5}}}},
        // 14 block sizes, linear and sRGB; native only. KHR ASTC extends GLES2 and later.
        ExtensionRow{kAstcLdrExtension, policy.astc, false, Announced::gles2, {{{0x93b0, 0x93bd}, {0x93d0, 0x93dd}}}},
        // Core in GLES 1.1 and independent of the vendor families; optional and rarely announced later.
        ExtensionRow{kPalettedExtension,
                     true,
                     true,
                     Announced::gles1,
                     {{{kPalette4Rgb8, kPalette8Rgb5A1}, {kPalette4Rgb8, kPalette8Rgb5A1}}}},
    };

    CompressedTextureCapabilities result;
    result.policy = policy;
    result.native_formats.assign(native_formats.begin(), native_formats.end());
    for (const auto& row : rows) {
        if (!row.decoded) continue;
        for (const auto& range : row.formats)
            for (auto format = range.first; format <= range.last; ++format)
                result.software_formats.push_back(format);
    }
    result.available_formats = result.native_formats;
    result.available_formats.insert(result.available_formats.end(), result.software_formats.begin(),
                                    result.software_formats.end());
    const auto unique = [](auto& formats) {
        std::sort(formats.begin(), formats.end());
        formats.erase(std::unique(formats.begin(), formats.end()), formats.end());
    };
    unique(result.native_formats);
    unique(result.software_formats);
    unique(result.available_formats);
    for (const auto format : result.available_formats) {
        const bool core = client_version >= 3 && format >= 0x9270 && format <= 0x9279;
        const bool selected = std::ranges::any_of(
            rows, [format](const ExtensionRow& row) { return row.selected && row.Contains(format); });
        if (policy.family == Family::all || core || selected) result.formats.push_back(format);
    }
    for (const auto& row : rows) {
        if (!row.selected) continue;
        const bool complete = std::ranges::all_of(row.formats, [&](const FormatRange& range) {
            for (auto format = range.first; format <= range.last; ++format)
                if (!std::ranges::binary_search(result.formats, format)) return false;
            return true;
        });
        if (!complete) continue;
        if (row.announced != Announced::gles1) result.extensions.push_back(row.extension);
        if (row.announced != Announced::gles2) result.gles1_extensions.push_back(row.extension);
    }
    return result;
}

const CompressedTextureCapabilities& AngleFrame::TextureCapabilities() {
#if OGPLAY_HAS_ANGLE
    if (!texture_capabilities_) {
        GLint count{};
        glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &count);
        RequireNoError("glGetIntegerv compressed format count");
        if (count < 0 || count > 16384) throw std::length_error("GLES compressed format count exceeds limit");
        std::vector<std::int32_t> formats(static_cast<std::size_t>(count));
        if (count != 0) {
            glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, formats.data());
            RequireNoError("glGetIntegerv compressed formats");
        }
        // ES2 guests normally run on ANGLE ES3. A true ES2 D3D11 context
        // has no texture swizzle to make native BC1 RGB opaque.
        if (Backend().renderer == AngleRenderer::d3d11 && !GetString(GL_VERSION).starts_with("OpenGL ES 3"))
            std::erase(formats, static_cast<std::int32_t>(kDxt1Rgb));
        // Only alias native Vulkan BC1 when both variants and channel swizzles exist.
        vulkan_bc1_rgba_ = Backend().renderer == AngleRenderer::vulkan &&
                           std::ranges::find(formats, static_cast<GLint>(kDxt1Rgb)) != formats.end() &&
                           std::ranges::find(formats, static_cast<GLint>(kDxt1Rgba)) != formats.end() &&
                           GetString(GL_VERSION).starts_with("OpenGL ES 3");
        if (Backend().renderer == AngleRenderer::vulkan && !vulkan_bc1_rgba_) dxt1_swizzles_.reset();
        texture_capabilities_ = BuildCompressedTextureCapabilities(formats, texture_policy_, ClientVersion());
    }
    return *texture_capabilities_;
#else
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::int32_t> AngleFrame::CompressedTextureFormats() {
    return TextureCapabilities().formats;
}

void AngleFrame::ValidateCompressedTextureFormat(const std::uint32_t format) {
    const auto& formats = TextureCapabilities().formats;
    if (std::find(formats.begin(), formats.end(), static_cast<std::int32_t>(format)) == formats.end())
        throw GlesApiError("compressed texture format is not published", 0x0500U);
}

std::vector<std::int32_t> AngleFrame::GetIntegers(const std::uint32_t parameter, const std::size_t count) {
    if (parameter == 0x86a2U || parameter == 0x86a3U) {
        auto formats = CompressedTextureFormats();
        if (parameter == 0x86a2U) formats = {static_cast<std::int32_t>(formats.size())};
        if (count != formats.size()) throw std::logic_error("GLES compressed query output size differs");
        return formats;
    }
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE integer query count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    std::vector<std::int32_t> values(count);
    glGetIntegerv(parameter, values.data());
    RequireNoError("glGetIntegerv");
    if (private_default_ && (parameter == 0x8CA6U || parameter == 0x8CAAU))
        for (auto& value : values)
            value = GuestFramebufferBinding(value);
    return values;
#else
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<std::uint8_t> AngleFrame::GetBooleans(const std::uint32_t parameter, const std::size_t count) {
    if (private_default_ && (parameter == 0x8CA6U || parameter == 0x8CAAU)) {
        const auto integers = GetIntegers(parameter, count);
        std::vector<std::uint8_t> result;
        for (const auto value : integers)
            result.push_back(value != 0);
        return result;
    }
    if (parameter == 0x86a2U || parameter == 0x86a3U) {
        const auto formats = GetIntegers(parameter, count);
        std::vector<std::uint8_t> values;
        for (const auto format : formats)
            values.push_back(format == 0 ? 0U : 1U);
        return values;
    }
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE boolean query count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    std::vector<GLboolean> native(count);
    glGetBooleanv(parameter, native.data());
    RequireNoError("glGetBooleanv");
    return {native.begin(), native.end()};
#else
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::vector<float> AngleFrame::GetFloats(const std::uint32_t parameter, const std::size_t count) {
    if (private_default_ && (parameter == 0x8CA6U || parameter == 0x8CAAU)) {
        const auto integers = GetIntegers(parameter, count);
        std::vector<float> result;
        for (const auto value : integers)
            result.push_back(static_cast<float>(value));
        return result;
    }
    if (parameter == 0x86a2U || parameter == 0x86a3U) {
        const auto formats = GetIntegers(parameter, count);
        std::vector<float> values;
        for (const auto format : formats)
            values.push_back(static_cast<float>(format));
        return values;
    }
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::length_error("ANGLE float query count overflows GLsizei");
    }
#if OGPLAY_HAS_ANGLE
    std::vector<float> values(count);
    glGetFloatv(parameter, values.data());
    RequireNoError("glGetFloatv");
    return values;
#else
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::string AngleFrame::GetString(const std::uint32_t parameter) {
#if OGPLAY_HAS_ANGLE
    const auto* value = glGetString(parameter);
    RequireNoError("glGetString");
    if (value == nullptr) throw std::runtime_error("glGetString returned null");
    auto result = std::string(reinterpret_cast<const char*>(value));
    if (parameter == 0x1f03U) {
        const auto& capabilities = TextureCapabilities();
        if (capabilities.policy.family != CompressedTextureFamily::all) {
            std::string filtered;
            std::size_t begin = 0;
            while ((begin = result.find_first_not_of(" \t\r\n", begin)) != std::string::npos) {
                const auto end = result.find_first_of(" \t\r\n", begin);
                const auto token = std::string_view(result).substr(begin, end - begin);
                const bool compression = token.find("compressed_") != token.npos ||
                                         token.find("texture_compression_") != token.npos ||
                                         token.find("pvrtc") != token.npos;
                if (!compression) {
                    filtered.append(token);
                    filtered.push_back(' ');
                }
                if (end == std::string::npos) break;
                begin = end;
            }
            result = std::move(filtered);
        }
        for (const auto extension : capabilities.extensions) {
            if (!HasExtensionToken(result, extension)) {
                if (!result.empty() && result.back() != ' ') result.push_back(' ');
                result.append(extension);
            }
        }
    }
    return result;
#else
    static_cast<void>(parameter);
    throw EglLifecycleError(EglOperation::unavailable, 0);
#endif
}

std::uint32_t AngleFrame::GetError() {
    if (!IsCurrentOnCallingThread()) {
        throw std::runtime_error("glGetError: ANGLE frame is not current on calling thread");
    }
#if OGPLAY_HAS_ANGLE
    return glGetError();
#else
    return 0;
#endif
}

}  // namespace ogplay::gles
