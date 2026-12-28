#include "ogplay/gles/private_buffers.h"
#include "runtime/boundary/services/buffer_mapping.h"
#include "runtime/boundary/services/graphics_dispatch.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "ogplay/cpu/cpu.h"
#include "ogplay/base/logger.h"
#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/dxt.h"
#include "ogplay/hal/diagnostic_trigger.h"
#include "ogplay/gles/atc.h"
#include "ogplay/gles/gles_call_preparation.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/gles_transfer_state.h"
#include "ogplay/gles/guest_transfer.h"
#include "ogplay/memory/address_space.h"
#include "runtime/boundary/services/gles_transfer_io.h"
#include "runtime/boundary/services/guest_gl_context.h"
#include "runtime/boundary/core/a32_call_frame.h"

namespace ogplay::runtime {
namespace {

constexpr auto kQueryStringPage = kBoundaryGles2Strings.Start();
constexpr std::uint32_t kQueryStringSlotBytes = 1024;
constexpr std::uint32_t kQueryStringSlotCount = 5;
constexpr std::uint32_t kArrayBuffer = 0x8892U;
constexpr std::uint32_t kElementArrayBuffer = 0x8893U;
constexpr std::uint32_t kStreamDraw = 0x88E0U;
constexpr std::uint32_t kByte = 0x1400U;
constexpr std::uint32_t kUnsignedByte = 0x1401U;
constexpr std::uint32_t kShort = 0x1402U;
constexpr std::uint32_t kUnsignedShort = 0x1403U;
constexpr std::uint32_t kFloat = 0x1406U;
constexpr std::uint32_t kFixed = 0x140CU;
constexpr std::size_t kMaximumVertexAttributes = 16U;

// These values are generated-catalog slots. ValidateGles2FunctionIds() makes
// catalog drift fail during boundary construction instead of misrouting a call.
enum class Gles2Function : gles::GlesThunkId {
    active_texture = 0, attach_shader = 1, bind_buffer = 3,
    bind_framebuffer = 4, bind_renderbuffer = 5, bind_texture = 6,
    blend_color = 7, blend_equation = 8, blend_func = 10,
    buffer_data = 12, check_framebuffer_status = 14, clear = 15,
    clear_color = 16, compile_shader = 20, create_program = 25,
    create_shader = 26, delete_buffers = 28, delete_framebuffers = 29,
    delete_program = 30, delete_renderbuffers = 31, delete_shader = 32,
    delete_textures = 33, disable = 38, disable_vertex_attrib_array = 39,
    draw_arrays = 40, draw_elements = 41, enable = 42,
    enable_vertex_attrib_array = 43, flush = 45,
    framebuffer_renderbuffer = 46, framebuffer_texture_2d = 47,
    gen_buffers = 49, gen_framebuffers = 50, gen_renderbuffers = 51,
    gen_textures = 52, generate_mipmap = 53, get_active_attrib = 54,
    get_active_uniform = 55, get_attrib_location = 57, get_error = 60,
    get_integerv = 63, get_program_info_log = 64, get_program_iv = 65,
    get_shader_info_log = 67, get_shader_iv = 70, get_string = 71,
    get_uniform_location = 74, is_enabled = 82, link_program = 89,
    pixel_store_i = 90, read_pixels = 92, renderbuffer_storage = 94,
    sample_coverage = 95, scissor = 96, shader_source = 98,
    tex_image_2d = 105, tex_parameter_i = 108, tex_sub_image_2d = 110,
    uniform_1f = 111, uniform_1fv = 112, uniform_1i = 113,
    uniform_1iv = 114, uniform_2fv = 116, uniform_2iv = 118,
    uniform_3fv = 120, uniform_3iv = 122, uniform_4f = 123,
    uniform_4fv = 124, uniform_4iv = 126, uniform_matrix_3fv = 128,
    uniform_matrix_4fv = 129, use_program = 130, vertex_attrib_4f = 138,
    vertex_attrib_pointer = 140, viewport = 141,
};

[[nodiscard]] constexpr gles::GlesThunkId Id(const Gles2Function function) {
    return static_cast<gles::GlesThunkId>(function);
}

void ValidateGles2FunctionIds() {
    static constexpr std::array expected{
        std::pair{Gles2Function::active_texture, std::string_view{"glActiveTexture"}},
        std::pair{Gles2Function::draw_arrays, std::string_view{"glDrawArrays"}},
        std::pair{Gles2Function::draw_elements, std::string_view{"glDrawElements"}},
        std::pair{Gles2Function::viewport, std::string_view{"glViewport"}},
    };
    for (const auto& [id, name] : expected) {
        if (gles::DescribeGlesFunction(gles::GlesApi::gles2, Id(id)).name != name) {
            throw std::logic_error("generated GLES2 function ids changed");
        }
    }
}

std::uint32_t QueryStringOffset(const std::uint32_t parameter) {
    switch (parameter) {
    case 0x1f00U: return 0;
    case 0x1f01U: return kQueryStringSlotBytes;
    case 0x1f02U: return kQueryStringSlotBytes * 2U;
    case 0x1f03U: return kQueryStringSlotBytes * 3U;
    case 0x8b8cU: return kQueryStringSlotBytes * 4U;
    default: throw gles::GlesApiError("glGetString", 0x0500U);
    }
}
[[nodiscard]] std::size_t VertexAttribScalarBytes(const std::uint32_t type,
                                                  const std::uint32_t version,
                                                  const std::int32_t size) {
    switch (type) {
    case kByte: case kUnsignedByte: return 1U;
    case kShort: case kUnsignedShort: return 2U;
    case kFloat: case kFixed: return 4U;
    case 0x140BU:  // GL_HALF_FLOAT
        if (version >= 3U) return 2U;
        break;
    case 0x1404U:  // GL_INT
    case 0x1405U:  // GL_UNSIGNED_INT
        if (version >= 3U) return 4U;
        break;
    case 0x8D9FU:  // GL_INT_2_10_10_10_REV
    case 0x8368U:  // GL_UNSIGNED_INT_2_10_10_10_REV
        if (version >= 3U && size == 4) return 1U;
        break;
    default:
        break;
    }
    throw gles::GlesApiError("glVertexAttribPointer", 0x0500U);
}
[[nodiscard]] std::uint64_t ClientArrayBytes(const std::int32_t size,
                                             const std::uint32_t type,
                                             const std::int32_t stride,
                                             const std::uint32_t maximum_index) {
    const auto packed =
        static_cast<std::uint64_t>(size) * VertexAttribScalarBytes(type, 2U, size);
    const auto step = stride == 0 ? packed : static_cast<std::uint64_t>(stride);
    if (maximum_index != 0U && step > (std::numeric_limits<std::uint64_t>::max() - packed) / maximum_index) {
        throw std::length_error("GLES2 client array byte range overflows");
    }
    return step * maximum_index + packed;
}
[[nodiscard]] std::uint32_t MaximumGuestIndex(const std::span<const std::byte> bytes,
                                              const std::uint32_t type) {
    return gles_io::MaximumGuestIndex(bytes, type,
                                      "GLES2 draw index type is unsupported");
}

}  // namespace

std::string GuestGlString(gles::AngleFrame& frame, const std::uint32_t parameter, const GuestGlIdentity& identity) {
    if (parameter == 0x1F00U && !identity.vendor.empty()) return identity.vendor;
    if (parameter == 0x1F01U && !identity.renderer.empty()) return identity.renderer;
    if (frame.ClientVersion() == 2) {
        if (parameter == 0x1F02U) return "OpenGL ES 2.0";
        if (parameter == 0x8B8CU) return "OpenGL ES GLSL ES 1.00";
    }
    auto value = frame.GetString(parameter);
    if (parameter == 0x1F02U || parameter == 0x8B8CU) {
        if (const auto suffix = value.find(" (ANGLE"); suffix != std::string::npos) value.erase(suffix);
    }
    return value;
}

std::vector<std::string_view> GuestGlesExtensions(gles::AngleFrame& frame) {
    auto values = frame.TextureCapabilities().extensions;
    // Applications may scan the list in order, so this token keeps its place before ATC.
    values.insert(std::ranges::find(values, gles::kAtcExtension), "GL_OES_rgb8_rgba8");
    std::ranges::copy(GuestGlesExtensions(frame.GetString(0x1F03U)), std::back_inserter(values));
    if (frame.ClientVersion() >= 3 && std::ranges::find(values, "GL_OES_mapbuffer") == values.end())
        values.push_back("GL_OES_mapbuffer");
    return values;
}

std::vector<std::string_view> GuestGlesExtensions(const std::string_view native_extensions) {
    std::vector<std::string_view> values;
    const auto supports = [native_extensions](const std::string_view extension) {
        std::size_t begin = 0;
        while ((begin = native_extensions.find_first_not_of(" \t\r\n", begin)) != std::string_view::npos) {
            const auto end = native_extensions.find_first_of(" \t\r\n", begin);
            if (native_extensions.substr(begin, end - begin) == extension) return true;
            if (end == std::string_view::npos) break;
            begin = end;
        }
        return false;
    };
    if (supports("GL_OES_EGL_image")) values.push_back("GL_OES_EGL_image");
    if (supports("GL_OES_EGL_image_external")) values.push_back("GL_OES_EGL_image_external");
    if (supports("GL_OES_mapbuffer") && supports("GL_EXT_map_buffer_range"))
        values.push_back("GL_OES_mapbuffer");
    // Core renderbuffer storage/attachment handlers already forward D24S8 to ANGLE.
    if (supports("GL_OES_packed_depth_stencil"))
        values.push_back("GL_OES_packed_depth_stencil");
    if (supports("GL_OES_depth_texture")) values.push_back("GL_OES_depth_texture");
    // These use the audited format/type pixel transfer and native ANGLE sampling.
    // Linear filtering is an additional capability; upload support alone is insufficient.
    if (supports("GL_OES_texture_float")) {
        values.push_back("GL_OES_texture_float");
        if (supports("GL_OES_texture_float_linear")) values.push_back("GL_OES_texture_float_linear");
    }
    return values;
}

void WarnUnpublishedCompressedTexture(gles::AngleFrame& frame, const std::uint32_t format, base::Logger* logger) {
    if (logger == nullptr) return;
    if (std::ranges::binary_search(frame.TextureCapabilities().formats, static_cast<std::int32_t>(format))) return;
    const auto context = static_cast<std::uint64_t>(frame.NativeContext());
    // The logger limits by message, so the message carries both the context and the format.
    logger->Write(base::LogLevel::warn, "runtime.gles.compressed_texture_rejected",
                  "Rejecting unpublished compressed texture format " + std::to_string(format) + " in context " +
                      std::to_string(context),
                  {}, {{"context", context}, {"format", static_cast<std::uint64_t>(format)}},
                  {.mode = base::RateLimitMode::first_and_count});
}

gles::EglContextTrace EglContextLogging(base::Logger* logger, std::string_view purpose) noexcept {
    if (!logger) return {};
    return {
        logger,
        [](void* owner, std::string_view action, std::string_view purpose, gles::EglHandle display,
           gles::EglHandle context, gles::EglHandle related) noexcept {
            try {
                static_cast<base::Logger*>(owner)->Write(base::LogLevel::info, "runtime.egl.context",
                                                         "EGL context lifecycle", {},
                                                         {{"action", std::string(action)},
                                                          {"purpose", std::string(purpose)},
                                                          {"host_tid", hal::CurrentNativeThreadId()},
                                                          {"display", static_cast<std::uint64_t>(display)},
                                                          {"context", static_cast<std::uint64_t>(context)},
                                                          {"related_context", static_cast<std::uint64_t>(related)}},
                                                         {.mode = base::RateLimitMode::none});
            } catch (...) {  // Diagnostics must not alter the result of an EGL operation.
            }
        },
        purpose,
    };
}

void LogCompressedTextureCapabilities(gles::AngleFrame& frame, base::Logger* logger) {
    if (logger == nullptr) return;
    if (const auto& device = frame.HostDevice()) {
        logger->Write(base::LogLevel::info, "runtime.gpu.device", "actual ANGLE host device verified", {},
                      {{"context", static_cast<std::uint64_t>(frame.NativeContext())},
                       {"name", device->name},
                       {"luid", device->luid},
                       {"driver", device->driver},
                       {"vendor_id", static_cast<std::uint64_t>(device->vendor_id)},
                       {"device_id", static_cast<std::uint64_t>(device->device_id)},
                       {"explicit_adapter", frame.Backend().adapter_luid.has_value()},
                       {"requested_luid", frame.Backend().adapter_luid.value_or(0)},
                       {"renderer", frame.GetString(0x1f01U)}},
                      {base::RateLimitMode::none});
    } else {
        // No adapter identity on this host: the unmodified renderer string still names the real GPU.
        logger->Write(base::LogLevel::info, "runtime.gpu.device", "ANGLE host renderer", {},
                      {{"renderer", frame.GetString(0x1f01U)}});
    }
    const auto& capabilities = frame.TextureCapabilities();
    const auto list = [](const auto& formats) {
        std::string result;
        for (const auto format : formats) {
            if (!result.empty()) result.push_back(',');
            result += std::to_string(format);
        }
        return result;
    };
    std::vector<std::int32_t> masked;
    for (const auto format : capabilities.available_formats) {
        if (std::find(capabilities.formats.begin(), capabilities.formats.end(), format) == capabilities.formats.end())
            masked.push_back(format);
    }
    logger->Write(base::LogLevel::info, "runtime.gles.capabilities", "compressed texture snapshot", {},
                  {{"context", static_cast<std::uint64_t>(frame.NativeContext())},
                   {"family", std::string(gles::CompressedTextureFamilyName(capabilities.policy.family))},
                   {"astc_declared", capabilities.policy.astc},
                   {"native_formats", list(capabilities.native_formats)},
                   {"software_formats", list(capabilities.software_formats)},
                   {"available_formats", list(capabilities.available_formats)},
                   {"published_formats", list(capabilities.formats)},
                   {"masked_formats", list(masked)}},
                  {base::RateLimitMode::none});
    if (capabilities.policy.astc &&
        std::ranges::find(capabilities.extensions, gles::kAstcLdrExtension) == capabilities.extensions.end())
        logger->Write(base::LogLevel::warn, "runtime.gles.capabilities",
                      "application declares ASTC textures but the host cannot provide them", {},
                      {{"context", static_cast<std::uint64_t>(frame.NativeContext())},
                       {"extension", std::string(gles::kAstcLdrExtension)}},
                      {base::RateLimitMode::none});
}

class AndroidBoundaryGles::Impl final {
public:
    Impl(memory::AddressSpace& address_space, GuestGlContext& context)
        : address_space_(address_space), context_(context) {
        ValidateGles2FunctionIds();
    }

    void SetBufferMappings(BufferMappingService& mappings) noexcept { mappings_ = &mappings; }

    void SetGuestGlIdentity(GuestGlIdentity identity) { gl_identity_ = std::move(identity); }

    std::optional<std::uint32_t> Dispatch(
        const gles::GlesThunkId function_id,
        const A32CallFrame& a32_call, gles::AngleFrame* const frame) {
        const auto symbol = gles::DescribeGlesFunction(
                                gles::GlesApi::gles2, function_id).name;
        const auto args = a32_call.RegisterArguments();
        const auto tid = a32_call.ThreadId();
        if (function_id == Id(Gles2Function::gen_buffers) ||
            function_id == Id(Gles2Function::gen_textures) ||
            function_id == Id(Gles2Function::gen_framebuffers) ||
            function_id == Id(Gles2Function::gen_renderbuffers)) {
            auto call = PrepareCall(function_id, std::span(args).first<2>(), tid);
            auto& current = RequireFrame(frame, symbol);
            auto names = function_id == Id(Gles2Function::gen_buffers)
                             ? current.GenerateBuffers(args[0])
                         : function_id == Id(Gles2Function::gen_textures)
                             ? current.GenerateTextures(args[0])
                         : function_id == Id(Gles2Function::gen_framebuffers)
                             ? current.GenerateFramebuffers(args[0])
                             : current.GenerateRenderbuffers(args[0]);
            WriteWords(Pointer(call), names);
            return 0;
        }
        if (function_id == Id(Gles2Function::delete_buffers) ||
            function_id == Id(Gles2Function::delete_textures) ||
            function_id == Id(Gles2Function::delete_framebuffers) ||
            function_id == Id(Gles2Function::delete_renderbuffers)) {
            auto call = PrepareCall(function_id, std::span(args).first<2>(), tid);
            auto names = ReadWords(Pointer(call));
            if (function_id == Id(Gles2Function::delete_buffers)) {
                std::erase_if(names, gles::IsPrivateBufferName);
                RequireFrame(frame, symbol).DeleteBuffers(names);
                if (mappings_) mappings_->RetireBuffers(context_.ShareGroup(), names);
                context_.Shared().transfer.DeleteBuffers(names);
            } else if (function_id == Id(Gles2Function::delete_textures)) {
                RequireFrame(frame, symbol).DeleteTextures(names);
                context_.Shared().DeleteTextures(names);
            } else if (function_id == Id(Gles2Function::delete_framebuffers)) {
                RequireFrame(frame, symbol).DeleteFramebuffers(names);
                context_.Shared().DeleteFramebuffers(names);
            } else {
                RequireFrame(frame, symbol).DeleteRenderbuffers(names);
                context_.Shared().DeleteRenderbuffers(names);
            }
            return 0;
        }
        if (function_id == Id(Gles2Function::bind_buffer)) {
            // These two bindings only replace a scalar. Copying transfer also
            // clones every cached uniform/query shape on each draw's rebind.
            if (args[0] == 0x8892U || args[0] == 0x8893U) {
                RequireFrame(frame, symbol).BindBuffer(args[0], args[1]);
                context_.Shared().transfer.BindBuffer(args[0], args[1]);
                return 0;
            }
            auto next = context_.Shared().transfer;
            next.BindBuffer(args[0], args[1]);
            RequireFrame(frame, symbol).BindBuffer(args[0], args[1]);
            context_.Shared().transfer = std::move(next);
            return 0;
        }
        if (function_id == Id(Gles2Function::buffer_data)) {
            auto call = PrepareCall(function_id, args, tid);
            const auto& data = Pointer(call);
            RequireFrame(frame, symbol).BufferData(
                args[0], args[1], OptionalBytes(data), args[3]);
            return 0;
        }
        if (function_id == Id(Gles2Function::active_texture)) {
            context_.Shared().ValidateActiveTexture(args[0]);
            RequireFrame(frame, symbol).ActiveTexture(args[0]);
            context_.Shared().SetActiveTexture(args[0]);
            return 0;
        }
        if (function_id == Id(Gles2Function::bind_texture)) {
            context_.Shared().ValidateTextureTarget(args[0]);
            RequireFrame(frame, symbol).BindTexture(args[0], args[1]);
            context_.Shared().BindTexture(args[0], args[1]);
            return 0;
        }
        if (function_id == Id(Gles2Function::bind_framebuffer)) {
            context_.Shared().ValidateFramebufferTarget(args[0]);
            RequireFrame(frame, symbol).BindFramebuffer(args[0], args[1]);
            context_.Shared().BindFramebuffer(args[0], args[1]);
            return 0;
        }
        if (function_id == Id(Gles2Function::bind_renderbuffer)) {
            context_.Shared().ValidateRenderbufferTarget(args[0]);
            RequireFrame(frame, symbol).BindRenderbuffer(args[0], args[1]);
            context_.Shared().BindRenderbuffer(args[0], args[1]);
            return 0;
        }
        if (function_id == Id(Gles2Function::check_framebuffer_status)) {
            return RequireFrame(frame, symbol).CheckFramebufferStatus(args[0]);
        }
        if (function_id == Id(Gles2Function::renderbuffer_storage)) {
            RequireFrame(frame, symbol).RenderbufferStorage(
                args[0], args[1], std::bit_cast<std::int32_t>(args[2]),
                std::bit_cast<std::int32_t>(args[3]));
            return 0;
        }
        if (function_id == Id(Gles2Function::framebuffer_texture_2d)) {
            RequireFrame(frame, symbol).FramebufferTexture2D(
                args[0], args[1], args[2], args[3],
                std::bit_cast<std::int32_t>(a32_call.Argument(4)));
            return 0;
        }
        if (function_id == Id(Gles2Function::framebuffer_renderbuffer)) {
            RequireFrame(frame, symbol).FramebufferRenderbuffer(
                args[0], args[1], args[2], args[3]);
            return 0;
        }
        if (function_id == Id(Gles2Function::generate_mipmap)) {
            auto& current = RequireFrame(frame, symbol);
            const auto base = current.ClientVersion() >= 3 ? current.GetTextureParameterInteger(args[0], 0x813cU) : 0;
            context_.Shared().RejectDxtUpdate(args[0], static_cast<std::uint32_t>(base));
            current.GenerateMipmap(args[0]);
            return 0;
        }
        if (function_id == Id(Gles2Function::pixel_store_i)) {
            const auto value = std::bit_cast<std::int32_t>(args[1]);
            // Validation depends only on pname/value; commit changes one scalar.
            gles::GlesTransferState validation;
            validation.PixelStore(args[0], value);
            RequireFrame(frame, symbol).PixelStore(args[0], value);
            context_.Shared().transfer.PixelStore(args[0], value);
            return 0;
        }
        if (function_id == Id(Gles2Function::tex_parameter_i)) {
            RequireFrame(frame, symbol).TextureParameter(
                args[0], args[1], std::bit_cast<std::int32_t>(args[2]));
            return 0;
        }
        if (function_id == Id(Gles2Function::tex_image_2d)) {
            std::array<std::uint32_t, 9> all{args[0], args[1], args[2], args[3]};
            for (std::size_t index = 4; index < all.size(); ++index) {
                all[index] = a32_call.Argument(index);
            }
            if (gles::IsDxtFormat(all[2]) || gles::IsDxtFormat(all[6]) || gles::IsAtcFormat(all[2]) ||
                gles::IsAtcFormat(all[6]))
                throw gles::GlesApiError(symbol, 0x0502U);
            if (context_.Shared().transfer.BoundBuffer(0x88ECU) != 0U) {
                RequireFrame(frame, symbol).TransferPixelBuffer(
                    gles::AngleFrame::PixelBufferOperation::image2d, all);
                context_.Shared().ForgetDxtLevel(all[0], all[1]);
                if (std::bit_cast<std::int32_t>(all[1]) == 0) {
                    context_.Shared().SetTextureBaseFormat(all[0], all[2]);
                    context_.Shared().SetTextureSize(all[0], std::bit_cast<std::int32_t>(all[3]),
                                                     std::bit_cast<std::int32_t>(all[4]));
                }
                return 0U;
            }
            auto call = PrepareCall(function_id, all, tid);
            const auto& pixels = Pointer(call);
            RequireFrame(frame, symbol).TextureImage2D(
                all[0], std::bit_cast<std::int32_t>(all[1]),
                std::bit_cast<std::int32_t>(all[2]),
                std::bit_cast<std::int32_t>(all[3]),
                std::bit_cast<std::int32_t>(all[4]),
                std::bit_cast<std::int32_t>(all[5]), all[6], all[7],
                OptionalBytes(pixels));
            context_.Shared().ForgetDxtLevel(all[0], all[1]);
            if (std::bit_cast<std::int32_t>(all[1]) == 0) {
                context_.Shared().SetTextureBaseFormat(all[0], all[2]);
                context_.Shared().SetTextureSize(all[0], std::bit_cast<std::int32_t>(all[3]),
                                                 std::bit_cast<std::int32_t>(all[4]));
            }
            return 0;
        }
        if (function_id == Id(Gles2Function::tex_sub_image_2d)) {
            std::array<std::uint32_t, 9> all{args[0], args[1], args[2], args[3]};
            for (std::size_t index = 4; index < all.size(); ++index) {
                all[index] = a32_call.Argument(index);
            }
            context_.Shared().RejectDxtUpdate(all[0], all[1]);
            if (gles::IsDxtFormat(all[6]) || gles::IsAtcFormat(all[6]) ||
                gles::IsAtcFormat(context_.Shared().TextureBaseFormat(all[0]).value_or(0U)))
                throw gles::GlesApiError(symbol, 0x0502U);
            if (context_.Shared().transfer.BoundBuffer(0x88ECU) != 0U) {
                RequireFrame(frame, symbol).TransferPixelBuffer(
                    gles::AngleFrame::PixelBufferOperation::sub2d, all);
                return 0U;
            }
            auto call = PrepareCall(function_id, all, tid);
            RequireFrame(frame, symbol).TextureSubImage2D(
                all[0], std::bit_cast<std::int32_t>(all[1]),
                std::bit_cast<std::int32_t>(all[2]),
                std::bit_cast<std::int32_t>(all[3]),
                std::bit_cast<std::int32_t>(all[4]),
                std::bit_cast<std::int32_t>(all[5]), all[6], all[7],
                Pointer(call).Bytes());
            return 0;
        }
        if (function_id == Id(Gles2Function::enable_vertex_attrib_array) ||
            function_id == Id(Gles2Function::disable_vertex_attrib_array)) {
            const auto index = args[0];
            RequireAttributeIndex(index);
            context_.Programmable().attributes[index].enabled =
                function_id == Id(Gles2Function::enable_vertex_attrib_array);
            context_.Programmable().attributes[index].enable_lr =
                a32_call.LinkRegister();
            RequireFrame(frame, symbol).SetVertexAttributeEnabled(
                index, context_.Programmable().attributes[index].enabled);
            return 0;
        }
        if (function_id == Id(Gles2Function::vertex_attrib_pointer)) {
            const auto index = args[0];
            RequireAttributeIndex(index);
            const auto size = std::bit_cast<std::int32_t>(args[1]);
            const auto type = args[2];
            const auto normalized = args[3] != 0;
            const auto stride = std::bit_cast<std::int32_t>(a32_call.Argument(4));
            const auto pointer = a32_call.Argument(5);
            if (size < 1 || size > 4) {
                throw gles::GlesApiError(symbol, 0x0501U);
            }
            if (stride < 0) {
                throw gles::GlesApiError(symbol, 0x0501U);
            }
            const auto client_version = RequireFrame(frame, symbol).ClientVersion();
            static_cast<void>(VertexAttribScalarBytes(
                type, static_cast<std::uint32_t>(client_version), size));
            std::array<std::uint32_t, 6> all{
                args[0], args[1], args[2], args[3],
                static_cast<std::uint32_t>(stride), pointer};
            auto call = PrepareCall(function_id, all, tid);
            if (call.pointers.size() != 1 || !call.pointers.front().deferred) {
                throw std::logic_error(
                    "glVertexAttribPointer expected a deferred pointer");
            }
            const auto buffer = context_.Shared().transfer.Snapshot().array_buffer;
            const auto saved_attribute = context_.Programmable().attributes[index];
            const auto current = saved_attribute.current;
            context_.Programmable().attributes[index] = {
                .size = size,
                .type = type,
                .normalized = normalized,
                .stride = stride,
                .pointer = pointer,
                .buffer = buffer,
                .enabled = context_.Programmable().attributes[index].enabled,
                .defined = true,
                .definition_lr = a32_call.LinkRegister(),
                .enable_lr = context_.Programmable().attributes[index].enable_lr,
                .current = current,
                .divisor = saved_attribute.divisor,
                .current_kind = saved_attribute.current_kind,
                .integer_current = saved_attribute.integer_current,
            };
            if (buffer != 0U) {
                RequireFrame(frame, symbol).VertexAttributePointer(
                    index, size, type, normalized, stride, pointer);
            }
            return 0;
        }
        if (function_id == Id(Gles2Function::uniform_1f)) {
            RequireFrame(frame, symbol).Uniform1f(
                std::bit_cast<std::int32_t>(args[0]),
                std::bit_cast<float>(args[1]));
            return 0;
        }
        if (function_id == Id(Gles2Function::uniform_1i)) {
            RequireFrame(frame, symbol).Uniform1i(
                std::bit_cast<std::int32_t>(args[0]),
                std::bit_cast<std::int32_t>(args[1]));
            return 0;
        }
        if (function_id == Id(Gles2Function::uniform_4f)) {
            RequireFrame(frame, symbol).Uniform4f(
                std::bit_cast<std::int32_t>(args[0]),
                std::bit_cast<float>(args[1]), std::bit_cast<float>(args[2]),
                std::bit_cast<float>(args[3]),
                std::bit_cast<float>(a32_call.Argument(4)));
            return 0;
        }
        if (function_id == Id(Gles2Function::uniform_matrix_3fv)) {
            auto call = PrepareCall(function_id, args, tid);
            const auto values = ReadFloats(Pointer(call));
            RequireFrame(frame, symbol).UniformMatrix3(
                std::bit_cast<std::int32_t>(args[0]),
                std::bit_cast<std::int32_t>(args[1]), args[2] != 0, values);
            return 0;
        }
        if (function_id == Id(Gles2Function::uniform_1fv) ||
            function_id == Id(Gles2Function::uniform_2fv) ||
            function_id == Id(Gles2Function::uniform_3fv) ||
            function_id == Id(Gles2Function::uniform_4fv) ||
            function_id == Id(Gles2Function::uniform_1iv) ||
            function_id == Id(Gles2Function::uniform_2iv) ||
            function_id == Id(Gles2Function::uniform_3iv) ||
            function_id == Id(Gles2Function::uniform_4iv)) {
            auto call = PrepareCall(function_id, std::span(args).first<3>(), tid);
            const auto components =
                function_id == Id(Gles2Function::uniform_1fv) ||
                        function_id == Id(Gles2Function::uniform_1iv) ? 1U :
                function_id == Id(Gles2Function::uniform_2fv) ||
                        function_id == Id(Gles2Function::uniform_2iv) ? 2U :
                function_id == Id(Gles2Function::uniform_3fv) ||
                        function_id == Id(Gles2Function::uniform_3iv) ? 3U : 4U;
            const auto count = std::bit_cast<std::int32_t>(args[1]);
            const auto floating =
                function_id == Id(Gles2Function::uniform_1fv) ||
                function_id == Id(Gles2Function::uniform_2fv) ||
                function_id == Id(Gles2Function::uniform_3fv) ||
                function_id == Id(Gles2Function::uniform_4fv);
            if (floating) {
                RequireFrame(frame, symbol).UniformFloats(
                    std::bit_cast<std::int32_t>(args[0]), count, components,
                    ReadFloats(Pointer(call)));
            } else {
                RequireFrame(frame, symbol).UniformIntegers(
                    std::bit_cast<std::int32_t>(args[0]), count, components,
                    ReadIntegers(Pointer(call)));
            }
            return 0;
        }
        if (function_id == Id(Gles2Function::uniform_matrix_4fv)) {
            auto call = PrepareCall(function_id, args, tid);
            RequireFrame(frame, symbol).UniformMatrix4(
                std::bit_cast<std::int32_t>(args[0]),
                std::bit_cast<std::int32_t>(args[1]), args[2] != 0,
                ReadFloats(Pointer(call)));
            return 0;
        }
        if (function_id == Id(Gles2Function::vertex_attrib_4f)) {
            RequireAttributeIndex(args[0]);
            const std::array current{
                std::bit_cast<float>(args[1]),
                std::bit_cast<float>(args[2]),
                std::bit_cast<float>(args[3]),
                std::bit_cast<float>(a32_call.Argument(4))};
            RequireFrame(frame, symbol).VertexAttribute4f(
                args[0], current[0], current[1], current[2], current[3]);
            context_.Programmable().attributes[args[0]].current = current;
            context_.Programmable().attributes[args[0]].current_kind = 0U;
            return 0;
        }
        if (function_id == Id(Gles2Function::get_active_attrib) ||
            function_id == Id(Gles2Function::get_active_uniform)) {
            std::array<std::uint32_t, 7> all{
                args[0], args[1], args[2], args[3], a32_call.Argument(4),
                a32_call.Argument(5), a32_call.Argument(6)};
            auto call = PrepareCall(function_id, all, tid);
            const auto result = function_id == Id(Gles2Function::get_active_attrib)
                ? RequireFrame(frame, symbol).GetActiveAttribute(all[0], all[1])
                : RequireFrame(frame, symbol).GetActiveUniform(all[0], all[1]);
            const auto length = gles_io::WriteText(Pointer(call, 6), result.name);
            WriteWord(Pointer(call, 3), length);
            WriteWord(Pointer(call, 4),
                      std::bit_cast<std::uint32_t>(result.size));
            WriteWord(Pointer(call, 5), result.type);
            return 0;
        }
        if (function_id == Id(Gles2Function::get_program_info_log) ||
            function_id == Id(Gles2Function::get_shader_info_log)) {
            auto call = PrepareCall(function_id, args, tid);
            const auto log = function_id == Id(Gles2Function::get_program_info_log)
                ? RequireFrame(frame, symbol).GetProgramInfoLog(args[0])
                : RequireFrame(frame, symbol).GetShaderInfoLog(args[0]);
            const auto length = gles_io::WriteText(Pointer(call, 3), log);
            WriteWord(Pointer(call, 2), length);
            return 0;
        }
        if (function_id == Id(Gles2Function::get_integerv)) {
            context_.Shared().transfer.SetQueryElementCount(args[0],
                RequireFrame(frame, symbol).StateQueryCount(args[0]));
            if (args[0] == 0x821DU) {
                // Validate the version/pname in the driver, then publish only
                // extensions with a complete guest boundary.
                static_cast<void>(RequireFrame(frame, symbol).GetIntegers(args[0], 1U));
                auto output = gles::GuestBuffer::Prepare(address_space_,
                    memory::GuestAddress{args[1]}, 4U,
                    gles::GuestTransferDirection::output, false, tid);
                const std::array count{static_cast<std::uint32_t>(GuestGlesExtensions(RequireFrame(frame, symbol)).size())};
                WriteWords(output, count);
                return 0U;
            }
            auto call = PrepareCall(function_id, std::span(args).first<2>(), tid);
            auto& output = Pointer(call);
            std::vector<std::uint32_t> words;
            if (args[0] == 0x0BA2U || args[0] == 0x0C10U) {
                static_cast<void>(RequireFrame(frame, symbol));
                const auto& logical = args[0] == 0x0BA2U
                                          ? context_.Shared().Viewport()
                                          : context_.Shared().Scissor();
                words.reserve(logical.size());
                for (const auto value : logical) {
                    words.push_back(std::bit_cast<std::uint32_t>(value));
                }
            } else if (args[0] == 0x8069U || args[0] == 0x8514U) {
                static_cast<void>(RequireFrame(frame, symbol));
                const auto target = args[0] == 0x8069U ? 0x0DE1U : 0x8513U;
                words.push_back(context_.Shared().BoundTexture(target));
            } else {
                const auto values = RequireFrame(frame, symbol).GetIntegers(
                    args[0], output.WritableBytes().size() / 4U);
                words.reserve(values.size());
                for (const auto value : values) {
                    words.push_back(std::bit_cast<std::uint32_t>(value));
                }
            }
            WriteWords(output, words);
            return 0;
        }
        if (function_id == Id(Gles2Function::get_string)) {
            if (frame == nullptr) return 0U;
            if (args[0] == 0x1F03U) {
                static_cast<void>(RequireFrame(frame, symbol));
                std::string value;
                for (const auto extension : GuestGlesExtensions(RequireFrame(frame, symbol))) {
                    value.append(extension); value.push_back(' ');
                }
                return WriteQueryString(args[0], value, tid);
            }
            return WriteQueryString(args[0], GuestGlString(RequireFrame(frame, symbol), args[0], gl_identity_), tid);
        }
        if (function_id == Id(Gles2Function::get_error)) {
            if (frame == nullptr) return 0U;
            if (const auto error = context_.Shared().TakeGuestError();
                error != 0U) {
                return error;
            }
            return RequireFrame(frame, symbol).GetError();
        }
        if (function_id == Id(Gles2Function::is_enabled) ||
            function_id == Id(Gles2Function::enable) ||
            function_id == Id(Gles2Function::disable)) {
            auto& current = RequireFrame(frame, symbol);
            // Only guest enum validation becomes a GL error; lifecycle and
            // backend failures retain their original exception category.
            try {
                context_.Shared().ValidateCapability(args[0]);
            } catch (const std::invalid_argument&) {
                throw gles::GlesApiError(symbol, 0x0500U);
            }
            if (function_id == Id(Gles2Function::is_enabled)) {
                return context_.Shared().Capability(args[0]) ? 1U : 0U;
            }
            const auto enabled = function_id == Id(Gles2Function::enable);
            current.SetCapability(args[0], enabled);
            context_.Shared().SetCapability(args[0], enabled);
            return 0;
        }
        if (function_id == Id(Gles2Function::blend_func)) {
            RequireFrame(frame, symbol).BlendFunction(args[0], args[1]);
            return 0;
        }
        if (function_id == Id(Gles2Function::blend_color)) {
            RequireFrame(frame, symbol).BlendColor(
                std::bit_cast<float>(args[0]), std::bit_cast<float>(args[1]),
                std::bit_cast<float>(args[2]), std::bit_cast<float>(args[3]));
            return 0;
        }
        if (function_id == Id(Gles2Function::blend_equation)) {
            RequireFrame(frame, symbol).BlendEquation(args[0]);
            return 0;
        }
        if (function_id == Id(Gles2Function::sample_coverage)) {
            RequireFrame(frame, symbol).SampleCoverage(
                std::bit_cast<float>(args[0]), args[1] != 0U);
            return 0;
        }
        if (function_id == Id(Gles2Function::flush)) {
            RequireFrame(frame, symbol).Flush();
            return 0;
        }
        if (function_id == Id(Gles2Function::draw_arrays)) {
            auto& current = RequireFrame(frame, symbol);
            const auto first = std::bit_cast<std::int32_t>(args[1]);
            const auto count = std::bit_cast<std::int32_t>(args[2]);
            if (first < 0 || count < 0) {
                throw gles::GlesApiError(symbol, 0x0501U);
            }
            if (count == 0) return 0;
            const auto maximum = static_cast<std::uint64_t>(first) +
                                 static_cast<std::uint64_t>(count) - 1U;
            if (maximum > std::numeric_limits<std::uint32_t>::max()) {
                throw std::length_error("GLES2 draw array index overflows");
            }
            StageClientAttributes(current, static_cast<std::uint32_t>(maximum),
                                  tid);
            current.DrawArrays(args[0], first, count);
            RestoreBufferBindings(current);
            return 0;
        }
        if (function_id == Id(Gles2Function::draw_elements)) {
            auto& current = RequireFrame(frame, symbol);
            const auto count = std::bit_cast<std::int32_t>(args[1]);
            const auto type = args[2];
            if (count < 0) {
                throw gles::GlesApiError(symbol, 0x0501U);
            }
            if (count == 0) return 0;
            auto call = PrepareCall(function_id, args, tid);
            if (call.pointers.size() != 1) {
                throw std::logic_error("glDrawElements expected one pointer");
            }
            const auto element_buffer =
                context_.Shared().transfer.Snapshot().element_array_buffer;
            if (element_buffer != 0U) {
                if (!call.pointers.front().deferred) {
                    throw std::logic_error(
                        "glDrawElements expected a deferred index offset");
                }
                if (HasEnabledClientAttribute()) {
                    const auto width = type == kUnsignedByte ? 1U : type == kUnsignedShort ? 2U : 0U;
                    if (width == 0U) throw gles::GlesApiError(symbol, 0x0500U);
                    const auto indices = current.ReadBufferRange(kElementArrayBuffer, args[3],
                        static_cast<std::uint64_t>(count) * width);
                    try {
                        StageClientAttributes(current, MaximumGuestIndex(indices, type), tid);
                        current.DrawElements(args[0], count, type, args[3]);
                    } catch (...) {
                        // Preserve the original transfer/draw failure if the
                        // backend also fails while restoring its bindings.
                        try { RestoreBufferBindings(current); } catch (...) {}
                        throw;
                    }
                    RestoreBufferBindings(current);
                    return 0;
                }
                current.DrawElements(args[0], count, type, args[3]);
                return 0;
            }
            if (call.pointers.front().deferred ||
                !call.pointers.front().transfer.has_value()) {
                throw std::logic_error(
                    "glDrawElements expected transferred client indices");
            }
            const auto indices = call.pointers.front().transfer->Bytes();
            const auto maximum = MaximumGuestIndex(indices, type);
            StageClientAttributes(current, maximum, tid);
            EnsureIndexStagingBuffer(current);
            current.BindBuffer(kElementArrayBuffer, context_.Programmable().index_staging_buffer);
            current.BufferData(kElementArrayBuffer,
                               static_cast<std::uint32_t>(indices.size()),
                               indices, kStreamDraw);
            current.DrawElements(args[0], count, type, 0U);
            RestoreBufferBindings(current);
            return 0;
        }
        if (function_id == Id(Gles2Function::read_pixels)) {
            std::array<std::uint32_t, 7> all{
                args[0], args[1], args[2], args[3],
                a32_call.Argument(4), a32_call.Argument(5),
                a32_call.Argument(6)};
            if (context_.Shared().transfer.BoundBuffer(0x88EBU) != 0U) {
                RequireFrame(frame, symbol).TransferPixelBuffer(
                    gles::AngleFrame::PixelBufferOperation::read, all);
                return 0U;
            }
            auto call = PrepareCall(function_id, all, tid);
            auto& output = Pointer(call);
            const auto layout = context_.Shared().transfer.PixelLayout2D(true,
                std::bit_cast<std::int32_t>(all[2]), std::bit_cast<std::int32_t>(all[3]), all[4], all[5]);
            std::vector<memory::ValidatedGuestWrite> rows;
            for (std::uint32_t row = 0; row < layout.rows; ++row) {
                rows.push_back(address_space_.PreflightWrite({memory::GuestAddress{all[6]}.Add(
                    layout.offset + row * layout.stride), layout.row_bytes}, tid));
            }
            RequireFrame(frame, symbol).ReadPixels(
                std::bit_cast<std::int32_t>(all[0]),
                std::bit_cast<std::int32_t>(all[1]),
                std::bit_cast<std::int32_t>(all[2]),
                std::bit_cast<std::int32_t>(all[3]), all[4], all[5],
                output.WritableBytes());
            for (std::uint32_t row = 0; row < layout.rows; ++row) {
                address_space_.WritePrevalidated(rows[row], output.Bytes().subspan(
                    static_cast<std::size_t>(layout.offset + row * layout.stride),
                    static_cast<std::size_t>(layout.row_bytes)));
            }
            return 0;
        }
        return std::nullopt;
    }

    [[nodiscard]] bool HasEnabledVertexAttribute() const noexcept {
        return std::ranges::any_of(context_.Programmable().attributes, [](const Attribute& attribute) {
            return attribute.enabled && attribute.defined;
        });
    }

    void SetVertexAttributeValue(const std::uint32_t index,
                                 const std::array<float, 4> value) {
        RequireAttributeIndex(index);
        context_.Programmable().attributes[index].current = value;
        context_.Programmable().attributes[index].current_kind = 0U;
    }

    [[nodiscard]] std::int32_t VertexAttributeParameter(
        const std::uint32_t index, const std::uint32_t parameter) const {
        RequireAttributeIndex(index);
        const auto& attribute = context_.Programmable().attributes[index];
        switch (parameter) {
        case 0x8622U: return attribute.enabled ? 1 : 0;
        case 0x8623U: return attribute.size;
        case 0x8624U: return attribute.stride;
        case 0x8625U: return static_cast<std::int32_t>(attribute.type);
        case 0x886AU: return attribute.normalized ? 1 : 0;
        case 0x889FU: return static_cast<std::int32_t>(attribute.buffer);
        default:
            throw std::invalid_argument(
                "GLES2 vertex attribute parameter is unsupported");
        }
    }

    [[nodiscard]] std::uint32_t VertexAttributePointerIdentity(
        const std::uint32_t index) const {
        RequireAttributeIndex(index);
        return context_.Programmable().attributes[index].pointer;
    }

    [[nodiscard]] gles::GlesTransferStateSnapshot TransferState() const noexcept {
        return context_.Shared().transfer.Snapshot();
    }

    void RestoreNativeState(gles::AngleFrame& frame) {
        const auto& shared = context_.Shared();
        if (frame.ClientVersion() >= 3) {
            const std::array words{context_.Programmable().vertex_array};
            static_cast<void>(frame.InvokeGles3Scalar(6U, words));
        }
        frame.UseProgram(shared.CurrentProgram());
        for (const auto& [binding, texture] : shared.TextureBindings()) {
            frame.ActiveTexture(binding.texture_unit);
            frame.BindTexture(binding.target, texture);
        }
        frame.ActiveTexture(shared.active_texture);
        frame.BindFramebuffer(0x8D40U, shared.Framebuffer());
        if (frame.ClientVersion() >= 3) frame.BindFramebuffer(0x8CA8U, shared.ReadFramebuffer());
        for (std::size_t index = 0; index < context_.Programmable().attributes.size(); ++index) {
            const auto& attribute = context_.Programmable().attributes[index];
            if (attribute.defined && attribute.buffer != 0U) {
                frame.BindBuffer(kArrayBuffer, attribute.buffer);
                if (attribute.integer) {
                    const std::array words{static_cast<std::uint32_t>(index),
                        static_cast<std::uint32_t>(attribute.size), attribute.type,
                        static_cast<std::uint32_t>(attribute.stride), attribute.pointer};
                    frame.InvokeGles3Offset(102U, words);
                } else {
                frame.VertexAttributePointer(
                    static_cast<std::uint32_t>(index), attribute.size,
                    attribute.type, attribute.normalized, attribute.stride,
                    attribute.pointer);
                }
            }
            frame.SetVertexAttributeEnabled(static_cast<std::uint32_t>(index),
                                            attribute.enabled);
            if (frame.ClientVersion() >= 3) {
                const std::array words{static_cast<std::uint32_t>(index), attribute.divisor};
                static_cast<void>(frame.InvokeGles3Scalar(97U, words));
            }
            if (attribute.current_kind != 0U && frame.ClientVersion() >= 3) {
                const std::array args{static_cast<std::uint32_t>(index)};
                auto words = attribute.integer_current;
                frame.InvokeGles3Words(attribute.current_kind == 1U ? 99U : 101U, args, words);
            } else frame.VertexAttribute4f(
                static_cast<std::uint32_t>(index), attribute.current[0],
                attribute.current[1], attribute.current[2],
                attribute.current[3]);
        }
        const auto buffers = shared.transfer.Snapshot();
        frame.BindBuffer(kArrayBuffer, buffers.array_buffer);
        frame.BindBuffer(kElementArrayBuffer, buffers.element_array_buffer);
    }

    void Reset() noexcept {
        context_.Reset();
        context_.Programmable().attributes = {};
        context_.Programmable().staging_buffers.clear();
        context_.Programmable().client_array_staging.clear();
        context_.Programmable().index_staging_buffer = 0;
    }

private:
    using Attribute = ProgrammableAttribute;

    static void RequireAttributeIndex(const std::uint32_t index) {
        if (index >= kMaximumVertexAttributes) {
            throw gles::GlesApiError("GLES2 vertex attribute", 0x0501U);
        }
    }

    [[nodiscard]] bool HasEnabledClientAttribute() const noexcept {
        return std::ranges::any_of(context_.Programmable().attributes, [](const Attribute& attribute) {
            return attribute.enabled && attribute.defined &&
                   attribute.buffer == 0U;
        });
    }

    void EnsureStagingBuffers(gles::AngleFrame& frame) {
        if (!context_.Programmable().staging_buffers.empty()) return;
        context_.Programmable().staging_buffers = frame.GeneratePrivateBuffers(kMaximumVertexAttributes, kArrayBuffer);
        context_.Programmable().client_array_staging.resize(kMaximumVertexAttributes);
    }

    void EnsureIndexStagingBuffer(gles::AngleFrame& frame) {
        if (context_.Programmable().index_staging_buffer != 0U) return;
        const auto buffers = frame.GeneratePrivateBuffers(1, kElementArrayBuffer);
        context_.Programmable().index_staging_buffer = buffers.front();
    }

    void StageClientAttributes(gles::AngleFrame& frame,
                               const std::uint32_t maximum_index,
                               const std::uint64_t thread_id) {
        if (!HasEnabledClientAttribute()) return;
        EnsureStagingBuffers(frame);
        for (std::size_t index = 0; index < context_.Programmable().attributes.size(); ++index) {
            const auto& attribute = context_.Programmable().attributes[index];
            if (!attribute.enabled || !attribute.defined ||
                attribute.buffer != 0U) {
                continue;
            }
            const auto bytes = ClientArrayBytes(
                attribute.size, attribute.type, attribute.stride, maximum_index);
            std::span<const std::byte> transfer;
            try {
                transfer = gles::PrepareGuestInput(
                    address_space_, memory::GuestAddress{attribute.pointer},
                    bytes, false, context_.Programmable().client_array_staging[index], thread_id);
            } catch (const gles::GuestTransferError& error) {
                throw gles::GuestTransferError(
                    "GLES2 client attribute " + std::to_string(index) +
                    " transfer failed: " + error.what() +
                    "; pointer=" + std::to_string(attribute.pointer) +
                    " bytes=" + std::to_string(bytes) +
                    " size=" + std::to_string(attribute.size) +
                    " type=" + std::to_string(attribute.type) +
                    " stride=" + std::to_string(attribute.stride) +
                    " definition_lr=" +
                    std::to_string(attribute.definition_lr) +
                    " enable_lr=" + std::to_string(attribute.enable_lr));
            }
            frame.BindBuffer(kArrayBuffer, context_.Programmable().staging_buffers[index]);
            frame.BufferData(kArrayBuffer,
                             static_cast<std::uint32_t>(transfer.size()),
                             transfer, kStreamDraw);
            frame.VertexAttributePointer(
                static_cast<std::uint32_t>(index), attribute.size,
                attribute.type, attribute.normalized, attribute.stride, 0U);
        }
    }

    void RestoreBufferBindings(gles::AngleFrame& frame) {
        const auto bound = context_.Shared().transfer.Snapshot();
        frame.BindBuffer(kArrayBuffer, bound.array_buffer);
        frame.BindBuffer(kElementArrayBuffer, bound.element_array_buffer);
    }

    gles::PreparedGlesCall PrepareCall(
        const gles::GlesThunkId function_id,
        const std::span<const std::uint32_t> args,
        const std::uint64_t tid) {
        return gles::PrepareGles2Call(
            address_space_, function_id, args, tid, &context_.Shared().transfer);
    }

    static gles::GuestBuffer& Pointer(gles::PreparedGlesCall& call) {
        if (call.pointers.size() != 1 ||
            !call.pointers.front().transfer.has_value()) {
            throw std::logic_error(
                "GLES resource handler expected one transferred pointer");
        }
        return *call.pointers.front().transfer;
    }

    static gles::GuestBuffer& Pointer(gles::PreparedGlesCall& call,
                                      const std::size_t parameter_index) {
        const auto found = std::ranges::find_if(
            call.pointers, [parameter_index](const auto& pointer) {
                return pointer.parameter_index == parameter_index;
            });
        if (found == call.pointers.end() || !found->transfer.has_value()) {
            throw std::logic_error(
                "GLES resource handler expected a transferred parameter");
        }
        return *found->transfer;
    }

    static std::vector<std::uint32_t> ReadWords(
        const gles::GuestBuffer& transfer) {
        return gles_io::ReadWordsAligned(transfer, "GLES name array is misaligned");
    }

    static std::vector<float> ReadFloats(const gles::GuestBuffer& transfer) {
        return gles_io::ValuesFromWords<float>(ReadWords(transfer));
    }

    static std::vector<std::int32_t> ReadIntegers(
        const gles::GuestBuffer& transfer) {
        return gles_io::ValuesFromWords<std::int32_t>(ReadWords(transfer));
    }

    static void WriteWord(gles::GuestBuffer& transfer,
                          const std::uint32_t word) {
        if (transfer.IsNull()) return;
        WriteWords(transfer, std::span(&word, 1));
    }

    static void WriteWords(gles::GuestBuffer& transfer,
                           const std::span<const std::uint32_t> words) {
        gles_io::WriteWordsExact(transfer, words,
                                 "GLES name output size differs");
    }

    static std::optional<std::span<const std::byte>> OptionalBytes(
        const gles::GuestBuffer& transfer) {
        if (transfer.IsNull()) return std::nullopt;
        return transfer.Bytes();
    }

    static gles::AngleFrame& RequireFrame(
        gles::AngleFrame* const frame, const std::string_view operation) {
        if (frame == nullptr) {
            throw std::runtime_error(
                std::string(operation) + " has no current ANGLE frame");
        }
        return *frame;
    }

    void EnsureQueryStringPage() {
        if (query_string_page_mapped_) return;
        const auto region_bytes = address_space_.PageSize() * 2U;
        if (region_bytes < kQueryStringSlotBytes * kQueryStringSlotCount ||
            region_bytes > kBoundaryGles2Strings.Size()) {
            throw std::length_error("guest region is too small for GLES query strings");
        }
        address_space_.Map({kQueryStringPage, region_bytes},
                           memory::PageProtection::read |
                               memory::PageProtection::write);
        address_space_.Protect({kQueryStringPage, region_bytes},
                               memory::PageProtection::read);
        query_string_page_mapped_ = true;
    }

    std::uint32_t WriteQueryString(const std::uint32_t parameter,
                                   const std::string_view value,
                                   const std::uint64_t tid) {
        const auto offset = QueryStringOffset(parameter);
        if (value.size() >= kQueryStringSlotBytes) {
            throw std::length_error("ANGLE query string exceeds its guest slot");
        }
        EnsureQueryStringPage();
        std::vector<std::byte> bytes;
        bytes.reserve(value.size() + 1U);
        for (const auto character : value) {
            bytes.push_back(static_cast<std::byte>(
                static_cast<unsigned char>(character)));
        }
        bytes.push_back(std::byte{});
        const auto region = memory::GuestRange{kQueryStringPage,
                                                address_space_.PageSize() * 2U};
        address_space_.Protect(region, memory::PageProtection::read |
                                         memory::PageProtection::write);
        try {
            address_space_.Write(kQueryStringPage.Add(offset), bytes, tid);
        } catch (...) {
            address_space_.Protect(region, memory::PageProtection::read);
            throw;
        }
        address_space_.Protect(region, memory::PageProtection::read);
        return kQueryStringPage.Add(offset).Value();
    }

    memory::AddressSpace& address_space_;
    GuestGlContext& context_;
    BufferMappingService* mappings_{};
    GuestGlIdentity gl_identity_;
    bool query_string_page_mapped_{};
};

AndroidBoundaryGles::AndroidBoundaryGles(memory::AddressSpace& address_space)
    : owned_context_(std::make_unique<GuestGlContext>()),
      impl_(std::make_unique<Impl>(address_space, *owned_context_)) {}
AndroidBoundaryGles::AndroidBoundaryGles(memory::AddressSpace& address_space,
                                         GuestGlContext& context)
    : impl_(std::make_unique<Impl>(address_space, context)) {}
AndroidBoundaryGles::~AndroidBoundaryGles() = default;
void AndroidBoundaryGles::SetBufferMappings(BufferMappingService& mappings) noexcept {
    impl_->SetBufferMappings(mappings);
}

void AndroidBoundaryGles::SetGuestGlIdentity(GuestGlIdentity identity) {
    impl_->SetGuestGlIdentity(std::move(identity));
}

std::optional<std::uint32_t> AndroidBoundaryGles::Dispatch(
    const std::string_view symbol,
    const A32CallFrame& call, gles::AngleFrame* const frame) {
    const auto function_id = gles::FindGlesFunction(
        gles::GlesApi::gles2, symbol);
    if (!function_id.has_value()) return std::nullopt;
    return Dispatch(*function_id, call, frame);
}

std::optional<std::uint32_t> AndroidBoundaryGles::Dispatch(
    const gles::GlesThunkId function_id,
    const A32CallFrame& call, gles::AngleFrame* const frame) {
    return impl_->Dispatch(function_id, call, frame);
}

bool AndroidBoundaryGles::HasEnabledVertexAttribute() const noexcept {
    return impl_->HasEnabledVertexAttribute();
}

void AndroidBoundaryGles::SetVertexAttributeValue(
    const std::uint32_t index, const std::array<float, 4> value) {
    impl_->SetVertexAttributeValue(index, value);
}

std::int32_t AndroidBoundaryGles::VertexAttributeParameter(
    const std::uint32_t index, const std::uint32_t parameter) const {
    return impl_->VertexAttributeParameter(index, parameter);
}

std::uint32_t AndroidBoundaryGles::VertexAttributePointerIdentity(
    const std::uint32_t index) const {
    return impl_->VertexAttributePointerIdentity(index);
}

gles::GlesTransferStateSnapshot
AndroidBoundaryGles::TransferState() const noexcept {
    return impl_->TransferState();
}

void AndroidBoundaryGles::RestoreNativeState(gles::AngleFrame& frame) {
    impl_->RestoreNativeState(frame);
}

void AndroidBoundaryGles::Reset() noexcept { impl_->Reset(); }

}  // namespace ogplay::runtime
