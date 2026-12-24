#include "runtime/boundary/services/guest_gl_context.h"

#include <algorithm>
#include <stdexcept>

#include "ogplay/gles/paletted.h"
#include "ogplay/gles/dxt.h"
#include "ogplay/gles/angle_frame.h"

namespace ogplay::runtime {

namespace {

constexpr std::uint32_t kTexture0 = 0x84C0U;
constexpr std::uint32_t kTexture31 = 0x84DFU;
constexpr std::uint32_t kTexture2d = 0x0DE1U;
constexpr std::uint32_t kTextureCubeMap = 0x8513U;
constexpr std::uint32_t kTexture3d = 0x806FU;
constexpr std::uint32_t kTexture2dArray = 0x8C1AU;

[[nodiscard]] std::uint32_t TextureBindingTargetForMetadata(
    const std::uint32_t target) {
    if (target >= 0x8515U && target <= 0x851AU) {
        return kTextureCubeMap;
    }
    if (target == kTexture2d || target == kTextureCubeMap ||
        target == kTexture3d || target == kTexture2dArray || target == 0x8D65U) return target;
    throw std::invalid_argument("shared GL texture metadata target is invalid");
}

void RequireFramebufferTarget(const std::uint32_t target) {
    if (target != 0x8D40U && target != 0x8CA8U && target != 0x8CA9U) {
        throw std::invalid_argument("shared GL framebuffer target is invalid");
    }
}

void RequireRenderbufferTarget(const std::uint32_t target) {
    if (target != 0x8D41U) {
        throw std::invalid_argument("shared GL renderbuffer target is invalid");
    }
}

void RequireCommonCapability(const std::uint32_t capability) {
    switch (capability) {
    case 0x0BE2U: case 0x0B44U: case 0x0B71U: case 0x0BD0U:
    case 0x8037U: case 0x809EU: case 0x80A0U: case 0x0C11U:
    case 0x0B90U:
    case 0x8C89U: case 0x8D69U:  // ES3 rasterizer discard / fixed primitive restart
        return;
    default:
        throw std::invalid_argument("shared GL capability is invalid");
    }
}

}  // namespace

void SharedGlState::ValidateActiveTexture(const std::uint32_t texture) const {
    if (texture < kTexture0 || texture > kTexture31) {
        throw std::invalid_argument("shared GL texture unit is outside GL_TEXTURE0..31");
    }
}

void SharedGlState::SetActiveTexture(const std::uint32_t texture) {
    ValidateActiveTexture(texture);
    active_texture = texture;
}

void SharedGlState::ValidateTextureTarget(const std::uint32_t target) const {
    if (target != kTexture2d && target != kTextureCubeMap &&
        target != kTexture3d && target != kTexture2dArray && target != 0x8D65U) {
        throw std::invalid_argument("shared GL texture target is invalid");
    }
}

void SharedGlState::BindTexture(const std::uint32_t target,
                                const std::uint32_t texture) {
    ValidateTextureTarget(target);
    bound_textures_[{active_texture, target}] = texture;
}

std::uint32_t SharedGlState::BoundTexture(const std::uint32_t target) const {
    return BoundTexture(active_texture, target);
}

std::uint32_t SharedGlState::BoundTexture(
    const std::uint32_t texture_unit, const std::uint32_t target) const {
    ValidateTextureTarget(target);
    if (texture_unit < kTexture0 || texture_unit > kTexture31) {
        throw std::invalid_argument("shared GL texture unit is outside GL_TEXTURE0..31");
    }
    const auto found = bound_textures_.find({texture_unit, target});
    return found == bound_textures_.end() ? 0U : found->second;
}

void SharedGlState::DeleteTextures(
    const std::span<const std::uint32_t> textures) noexcept {
    for (const auto texture : textures) {
        std::erase_if(objects_->generate_mipmap, [texture](const auto& entry) {
            return entry.first.texture == texture;
        });
        std::erase_if(objects_->dxt_levels, [texture](const auto& entry) { return entry.first.texture == texture; });
        std::erase_if(objects_->texture_base_formats, [texture](const auto& entry) {
            return entry.first.texture == texture;
        });
        std::erase_if(objects_->texture_sizes, [texture](const auto& entry) { return entry.first.texture == texture; });
        std::erase_if(objects_->texture_crops, [texture](const auto& entry) { return entry.first.texture == texture; });
        for (auto& [binding, bound] : bound_textures_) {
            static_cast<void>(binding);
            if (bound == texture) bound = 0U;
        }
    }
}

void SharedGlState::SetTextureBaseFormat(const std::uint32_t target,
                                         const std::uint32_t format) {
    const auto binding_target = TextureBindingTargetForMetadata(target);
    objects_->texture_base_formats[{BoundTexture(binding_target), binding_target}] =
        format;
}

std::optional<std::uint32_t> SharedGlState::TextureBaseFormat(
    const std::uint32_t target) const {
    return TextureBaseFormat(active_texture, target);
}

std::optional<std::uint32_t> SharedGlState::TextureBaseFormat(
    const std::uint32_t texture_unit, const std::uint32_t target) const {
    const auto binding_target = TextureBindingTargetForMetadata(target);
    const auto found = objects_->texture_base_formats.find(
        {BoundTexture(texture_unit, binding_target), binding_target});
    if (found == objects_->texture_base_formats.end()) return std::nullopt;
    return found->second;
}

void SharedGlState::SetTextureSize(const std::uint32_t target, const std::int32_t width, const std::int32_t height) {
    const auto binding = TextureBindingTargetForMetadata(target);
    objects_->texture_sizes[{BoundTexture(binding), binding}] = {width, height};
}

SharedGlState::LevelKey SharedGlState::ImageKey(const std::uint32_t target, const std::uint32_t level) const {
    return {BoundTexture(TextureBindingTargetForMetadata(target)), target, level};
}

void SharedGlState::ForgetDxtLevel(const std::uint32_t target, const std::uint32_t level) {
    if (!objects_->dxt_levels.empty()) objects_->dxt_levels.erase(ImageKey(target, level));
}

void SharedGlState::RejectDxtUpdate(const std::uint32_t target, const std::uint32_t level) const {
    if (objects_->dxt_levels.empty()) return;
    if (target == kTextureCubeMap) {
        for (auto face = 0x8515U; face <= 0x851AU; ++face)
            RejectDxtUpdate(face, level);
    } else if ((target == kTexture2d || target == kTexture2dArray || (target >= 0x8515U && target <= 0x851AU)) &&
               objects_->dxt_levels.contains(ImageKey(target, level))) {
        throw gles::GlesApiError("operation on compressed DXT level", 0x0502U);
    }
}

void SharedGlState::ValidateDxt(gles::AngleFrame& frame, const std::span<const std::uint32_t> a, const bool sub,
                                const bool array) const {
    constexpr auto invalid_enum = 0x0500U, invalid_value = 0x0501U, invalid_operation = 0x0502U;
    const auto format = a[sub ? (array ? 8 : 6) : 2];
    if (!gles::IsDxtFormat(format)) {
        if (sub && !objects_->dxt_levels.empty()) {
            frame.ValidateCompressedTextureFormat(format);
            RejectDxtUpdate(a[0], a[1]);
        }
        return;
    }
    frame.ValidateCompressedTextureFormat(format);
    const bool face = a[0] >= 0x8515U && a[0] <= 0x851AU;
    if (array && a[0] == kTexture3d) throw gles::GlesApiError("DXT volume", invalid_operation);
    if (array ? a[0] != kTexture2dArray : a[0] != kTexture2d && !face)
        throw gles::GlesApiError("DXT target", invalid_enum);
    const auto extent = sub ? (array ? 5U : 4U) : 3U;
    const auto w = a[extent], h = a[extent + 1], d = array ? a[extent + 2] : 1U;
    const auto size = a[extent + (array ? 4 : 3)];
    if (a[1] > 30 || w > INT32_MAX || h > INT32_MAX || d > INT32_MAX || size > INT32_MAX ||
        (!sub && (a[extent + (array ? 3 : 2)] != 0 || (face && w != h))))
        throw gles::GlesApiError("DXT dimensions", invalid_value);
    const auto slice = gles::DxtImageBytes(w, h, format);
    if ((d && slice > size / d) || slice * d != size) throw gles::GlesApiError("DXT imageSize", invalid_value);
    if (!sub) return;
    const auto found = objects_->dxt_levels.find(ImageKey(a[0], a[1]));
    if (found == objects_->dxt_levels.end() || found->second.format != format)
        throw gles::GlesApiError("DXT sub-image level or format", invalid_operation);
    const auto& level = found->second;
    const auto x = a[2], y = a[3], z = array ? a[4] : 0U;
    if (x > level.width || w > level.width - x || y > level.height || h > level.height - y || z > level.layers ||
        d > level.layers - z)
        throw gles::GlesApiError("DXT sub-image bounds", invalid_value);
    if (x % 4 || y % 4 || (w % 4 && x + w != level.width) || (h % 4 && y + h != level.height))
        throw gles::GlesApiError("DXT block alignment", invalid_operation);
}

void SharedGlState::SetDxtStorage(const std::span<const std::uint32_t> a) {
    if (!gles::IsDxtFormat(a[2])) return;
    const auto first = a[0] == kTextureCubeMap ? 0x8515U : a[0];
    const auto last = a[0] == kTextureCubeMap ? 0x851AU : a[0];
    const auto layers = a[0] == kTexture2dArray ? static_cast<std::int32_t>(a[5]) : 1;
    for (auto face = first; face <= last; ++face) {
        auto w = static_cast<std::int32_t>(a[3]), h = static_cast<std::int32_t>(a[4]);
        for (std::uint32_t level = 0; level < a[1]; ++level) {
            SetCompressedImage(face, static_cast<std::int32_t>(level), a[2], w, h, layers);
            w = std::max(1, w / 2);
            h = std::max(1, h / 2);
        }
    }
}

void SharedGlState::SetCompressedImage(const std::uint32_t target, const std::int32_t level,
                                       const std::uint32_t internal_format, const std::int32_t width,
                                       const std::int32_t height, const std::int32_t layers) {
    if (gles::IsDxtFormat(internal_format)) {
        objects_->dxt_levels[ImageKey(target, static_cast<std::uint32_t>(level))] = {
            internal_format, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
            static_cast<std::uint32_t>(layers)};
    } else if (gles::IsPalettedFormat(internal_format)) {
        for (auto l = 0; l <= -level; ++l)
            ForgetDxtLevel(target, static_cast<std::uint32_t>(l));
    } else {
        ForgetDxtLevel(target, static_cast<std::uint32_t>(level));
    }
    // A paletted upload always defines level zero, and stores the expanded palette entries.
    const bool paletted = gles::IsPalettedFormat(internal_format);
    if (level != 0 && !paletted) return;
    SetTextureBaseFormat(target, paletted ? gles::DescribePalettedFormat(internal_format).format : internal_format);
    SetTextureSize(target, width, height);
}

std::array<std::int32_t, 2> SharedGlState::TextureSize(const std::uint32_t unit) const {
    const auto found = objects_->texture_sizes.find({BoundTexture(unit, 0x0DE1U), 0x0DE1U});
    return found == objects_->texture_sizes.end() ? std::array<std::int32_t, 2>{} : found->second;
}

void SharedGlState::SetTextureCrop(const std::uint32_t target, const std::array<std::int32_t, 4> crop) {
    ValidateTextureTarget(target);
    objects_->texture_crops[{BoundTexture(target), target}] = crop;
}

std::array<std::int32_t, 4> SharedGlState::TextureCrop(const std::uint32_t unit) const {
    const auto found = objects_->texture_crops.find({BoundTexture(unit, 0x0DE1U), 0x0DE1U});
    return found == objects_->texture_crops.end() ? std::array<std::int32_t, 4>{} : found->second;
}

void SharedGlState::SetGenerateMipmap(const std::uint32_t target,
                                      const bool enabled) {
    const auto binding_target = TextureBindingTargetForMetadata(target);
    objects_->generate_mipmap[{BoundTexture(binding_target), binding_target}] = enabled;
}

bool SharedGlState::GenerateMipmapEnabled(const std::uint32_t target) const {
    const auto binding_target = TextureBindingTargetForMetadata(target);
    const auto found = objects_->generate_mipmap.find(
        {BoundTexture(binding_target), binding_target});
    return found != objects_->generate_mipmap.end() && found->second;
}

void SharedGlState::ValidateFramebufferTarget(
    const std::uint32_t target) const {
    RequireFramebufferTarget(target);
}

void SharedGlState::BindFramebuffer(const std::uint32_t target,
                                    const std::uint32_t framebuffer) {
    ValidateFramebufferTarget(target);
    if (target != 0x8CA8U) framebuffer_ = framebuffer;
    if (target != 0x8CA9U) read_framebuffer_ = framebuffer;
}

void SharedGlState::ValidateRenderbufferTarget(
    const std::uint32_t target) const {
    RequireRenderbufferTarget(target);
}

void SharedGlState::BindRenderbuffer(const std::uint32_t target,
                                     const std::uint32_t renderbuffer) {
    ValidateRenderbufferTarget(target);
    renderbuffer_ = renderbuffer;
}

void SharedGlState::DeleteFramebuffers(
    const std::span<const std::uint32_t> framebuffers) noexcept {
    if (std::ranges::find(framebuffers, read_framebuffer_) != framebuffers.end()) read_framebuffer_ = 0U;
    if (std::ranges::find(framebuffers, framebuffer_) != framebuffers.end()) {
        framebuffer_ = 0U;
    }
}

void SharedGlState::DeleteRenderbuffers(
    const std::span<const std::uint32_t> renderbuffers) noexcept {
    if (std::ranges::find(renderbuffers, renderbuffer_) != renderbuffers.end()) {
        renderbuffer_ = 0U;
    }
}

std::uint32_t SharedGlState::Framebuffer() const noexcept { return framebuffer_; }
std::uint32_t SharedGlState::Renderbuffer() const noexcept { return renderbuffer_; }

void SharedGlState::SetViewport(
    const std::array<std::int32_t, 4> viewport) noexcept {
    viewport_ = viewport;
}

void SharedGlState::SetScissor(
    const std::array<std::int32_t, 4> scissor) noexcept {
    scissor_ = scissor;
}

const std::array<std::int32_t, 4>& SharedGlState::Viewport() const noexcept {
    return viewport_;
}

const std::array<std::int32_t, 4>& SharedGlState::Scissor() const noexcept {
    return scissor_;
}

void SharedGlState::SetClearColor(const std::array<float, 4> color) noexcept {
    clear_color_ = color;
}

void SharedGlState::SetClearDepth(const float depth) noexcept {
    clear_depth_ = depth;
}

void SharedGlState::SetClearStencil(const std::int32_t stencil) noexcept {
    clear_stencil_ = stencil;
}

const std::array<float, 4>& SharedGlState::ClearColor() const noexcept {
    return clear_color_;
}

float SharedGlState::ClearDepth() const noexcept { return clear_depth_; }
std::int32_t SharedGlState::ClearStencil() const noexcept { return clear_stencil_; }

void SharedGlState::ValidateCapability(
    const std::uint32_t capability) const {
    RequireCommonCapability(capability);
}

void SharedGlState::SetCapability(const std::uint32_t capability,
                                  const bool enabled) {
    ValidateCapability(capability);
    capabilities_[capability] = enabled;
}

bool SharedGlState::Capability(const std::uint32_t capability) const {
    ValidateCapability(capability);
    const auto found = capabilities_.find(capability);
    return found != capabilities_.end() && found->second;
}

void SharedGlState::SetCurrentProgram(const std::uint32_t program) noexcept {
    current_program_ = program;
}

std::uint32_t SharedGlState::CurrentProgram() const noexcept {
    return current_program_;
}

const std::map<TextureBindingKey, std::uint32_t>&
SharedGlState::TextureBindings() const noexcept {
    return bound_textures_;
}

void SharedGlState::SetGuestError(const std::uint32_t error) noexcept {
    if (guest_error_ == 0U) guest_error_ = error;
}

std::uint32_t SharedGlState::TakeGuestError() noexcept {
    const auto error = guest_error_;
    guest_error_ = 0U;
    return error;
}

void SharedGlState::Reset() noexcept {
    transfer = {};
    active_texture = 0x84C0U;
    bound_textures_.clear();
    objects_ = std::make_shared<ObjectMetadata>();
    framebuffer_ = 0U;
    read_framebuffer_ = 0U;
    renderbuffer_ = 0U;
    viewport_ = {};
    scissor_ = {};
    clear_color_ = {};
    clear_depth_ = 1.0F;
    clear_stencil_ = 0;
    capabilities_.clear();
    current_program_ = 0U;
    guest_error_ = 0U;
}

void NativeGlState::BeginFixedDraw() {
    if (fixed_draw_active_) {
        throw std::logic_error("nested GLES1 fixed draw native transaction");
    }
    fixed_draw_active_ = true;
}

void NativeGlState::EndFixedDraw() {
    if (!fixed_draw_active_) {
        throw std::logic_error("GLES1 fixed draw native transaction is not active");
    }
    fixed_draw_active_ = false;
}

bool NativeGlState::FixedDrawActive() const noexcept {
    return fixed_draw_active_;
}

void NativeGlState::Reset() noexcept { fixed_draw_active_ = false; }

GuestGlContext::GuestGlContext(const GuestGlContextId id) : id_(id) {
    if (id_ == 0U) {
        throw std::invalid_argument("guest GL context identity must not be zero");
    }
}

GuestGlContextId GuestGlContext::Id() const noexcept { return id_; }

SharedGlState& GuestGlContext::Shared() noexcept { return shared_; }

const SharedGlState& GuestGlContext::Shared() const noexcept { return shared_; }

NativeGlState& GuestGlContext::Native() noexcept { return native_; }

const NativeGlState& GuestGlContext::Native() const noexcept { return native_; }

GuestGlRenderer GuestGlContext::SelectDrawRenderer(
    const bool fixed_vertex_array_enabled,
    const bool programmable_attribute_enabled) const noexcept {
    if (!fixed_vertex_array_enabled && programmable_attribute_enabled &&
        shared_.CurrentProgram() != 0U) {
        return GuestGlRenderer::programmable;
    }
    return GuestGlRenderer::fixed_function;
}

void GuestGlContext::Reset() noexcept {
    shared_.Reset();
    native_.Reset();
    programmable_ = {};
}

}  // namespace ogplay::runtime
