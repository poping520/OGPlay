#include "ogplay/gles/angle_frame.h"
#include "ogplay/gles/dxt.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <mutex>

#include <GLES3/gl3.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES2/gl2ext.h>
#undef GL_GLEXT_PROTOTYPES

namespace ogplay::gles {
namespace {
constexpr std::array<GLenum, 3> kDxtTargets{GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_2D_ARRAY};
constexpr std::array<GLenum, 3> kDxtBindings{GL_TEXTURE_BINDING_2D, GL_TEXTURE_BINDING_CUBE_MAP,
                                             GL_TEXTURE_BINDING_2D_ARRAY};

bool IsSwizzle(GLenum pname) {
    return pname >= GL_TEXTURE_SWIZZLE_R && pname <= GL_TEXTURE_SWIZZLE_A;
}

// Object names and enums come back from glGetIntegerv as signed values.
GLuint QueryUnsigned(GLenum pname) {
    GLint value{};
    glGetIntegerv(pname, &value);
    return static_cast<GLuint>(value);
}

}  // namespace

// D3D11 uses BC1_UNORM for both variants. On Vulkan, changing the actual
// BC1 format during ANGLE's mutable image respecification loses the old mip.
// Use one native BC1 storage format and compose opaque RGB with guest swizzles.
struct AngleFrame::Dxt1Swizzles {
    std::mutex mutex;
    std::unordered_map<std::uint32_t, Dxt1Texture> textures;
    std::atomic_uint mixed_count{};
};

void AngleFrame::InitDxt1Swizzles(const ShareContext& share) {
    if (Backend().renderer == AngleRenderer::d3d11 || Backend().renderer == AngleRenderer::vulkan)
        dxt1_swizzles_ = share.swizzles ? share.swizzles : std::make_shared<Dxt1Swizzles>();
}

void AngleFrame::DeleteDxt1Levels(const std::span<const std::uint32_t> textures) {
    if (dxt1_swizzles_) {
        std::scoped_lock lock(dxt1_swizzles_->mutex);
        for (const auto name : textures) {
            const auto removed = dxt1_swizzles_->textures.extract(name);
            if (removed && removed.mapped().mixed) --dxt1_swizzles_->mixed_count;
        }
    }
}

std::uint32_t AngleFrame::NativeCompressedFormat(const std::uint32_t format) const {
    return vulkan_bc1_rgba_ && format == kDxt1Rgb ? kDxt1Rgba : format;
}

void AngleFrame::DefineDxt1Level(std::uint32_t target, std::int32_t level, std::uint32_t format, bool storage) {
    UpdateTextureSwizzle(target, 0, level, format, storage);
}

void AngleFrame::UpdateTextureSwizzle(std::uint32_t target, std::uint32_t parameter, std::int32_t level,
                                      std::uint32_t format, bool storage) {
    if (!dxt1_swizzles_ ||
        (parameter && parameter != GL_TEXTURE_BASE_LEVEL && parameter != GL_TEXTURE_MAX_LEVEL && !IsSwizzle(parameter)))
        return;
    const auto face = target - GL_TEXTURE_CUBE_MAP_POSITIVE_X;
    if (face < 6) target = GL_TEXTURE_CUBE_MAP;
    const bool rgb = format == kDxt1Rgb;
    const bool rgba = vulkan_bc1_rgba_ && format == kDxt1Rgba && !storage;
    const auto it = std::ranges::find(kDxtTargets, target);
    if (it == kDxtTargets.end()) return;
    const auto index = static_cast<std::size_t>(it - kDxtTargets.begin());
    auto& local = default_dxt1_[index];
    std::scoped_lock lock(dxt1_swizzles_->mutex);
    auto& textures = dxt1_swizzles_->textures;
    if (!rgb && !rgba && textures.empty() && !local.levels.rgb && !local.levels.rgba) return;
    const auto name = QueryUnsigned(kDxtBindings[index]);
    RequireNoError("DXT1 texture binding");
    if (name && !rgb && !rgba && !textures.contains(name)) return;
    auto& state = name ? textures[name] : local;
    // A mutable level may be redefined independently; only the effective
    // base format controls sampling. Immutable storage has one format for all levels.
    if (!parameter) {
        const auto bit = storage ? ~0U : 1U << level;
        const auto update = [&](Dxt1Levels& levels) {
            levels.rgb = rgb ? levels.rgb | bit : levels.rgb & ~bit;
            levels.rgba = rgba ? levels.rgba | bit : levels.rgba & ~bit;
        };
        if (face < 6) {
            if (!state.faces) state.faces = std::make_unique<std::array<Dxt1Levels, 6>>();
            update((*state.faces)[face]);
            state.levels = {};
            for (const auto& f : *state.faces) {
                state.levels.rgb |= f.rgb;
                state.levels.rgba |= f.rgba;
            }
        } else {
            if (storage) state.faces.reset();
            update(state.levels);
        }
    }
    GLint base{};
    glGetTexParameteriv(target, GL_TEXTURE_BASE_LEVEL, &base);
    RequireNoError("DXT1 base level");
    // Normalizing the storage format must not turn a mixed-format mip chain
    // into a complete one. Only levels inside the active mip range matter.
    const auto base_bit = base >= 0 && base < 32 ? 1U << base : 0U;
    state.mixed_faces = (state.levels.rgb & state.levels.rgba & base_bit) != 0;
    bool mixed = state.mixed_faces;
    if (!mixed && state.levels.rgb && state.levels.rgba && ((state.levels.rgb | state.levels.rgba) & base_bit)) {
        GLint width{}, height{}, maximum{};
        const GLenum image = target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X : target;
        glGetTexLevelParameterivANGLE(image, base, GL_TEXTURE_WIDTH_ANGLE, &width);
        glGetTexLevelParameterivANGLE(image, base, GL_TEXTURE_HEIGHT_ANGLE, &height);
        glGetTexParameteriv(target, GL_TEXTURE_MAX_LEVEL, &maximum);
        RequireNoError("DXT1 mip range");
        const auto levels = std::bit_width(static_cast<unsigned>(std::max(width, height)));
        const auto count = std::clamp<std::int64_t>(std::int64_t{maximum} - base + 1, 0, levels);
        const auto range = ((1U << count) - 1U) << base;
        mixed = (state.levels.rgb & range) && (state.levels.rgba & range);
    }
    if (state.mixed != mixed) {
        state.mixed = mixed;
        if (name) {
            if (mixed)
                ++dxt1_swizzles_->mixed_count;
            else
                --dxt1_swizzles_->mixed_count;
        }
    }
    if (!parameter && !storage && level != base) {
        if (name && !state.levels.rgb && !state.levels.rgba) textures.erase(name);
        return;
    }
    const bool opaque = state.levels.rgb == ~0U || (state.levels.rgb & base_bit);
    for (GLenum p = GL_TEXTURE_SWIZZLE_R; p <= GL_TEXTURE_SWIZZLE_A; ++p) {
        if (IsSwizzle(parameter) && p != parameter) continue;
        const auto bit = static_cast<std::uint8_t>(1U << (p - GL_TEXTURE_SWIZZLE_R));
        // A successful guest write supersedes the previous replacement, even for GL_ONE.
        if (p == parameter) state.alpha_mask &= ~bit;
        if (state.alpha_mask & bit) {
            if (!opaque) {
                glTexParameteri(target, p, GL_ALPHA);
                state.alpha_mask &= ~bit;
            }
        } else if (opaque) {
            GLint value{};
            glGetTexParameteriv(target, p, &value);
            if (value == GL_ALPHA) {
                glTexParameteri(target, p, GL_ONE);
                state.alpha_mask |= bit;
            }
        }
    }
    RequireNoError("DXT1 texture swizzle");
    if (name && !state.levels.rgb && !state.levels.rgba) textures.erase(name);
}

bool AngleFrame::ReplacesAlpha(std::uint32_t target, std::uint32_t parameter) const {
    if (!dxt1_swizzles_ || !IsSwizzle(parameter)) return false;
    const auto it = std::ranges::find(kDxtTargets, target);
    if (it == kDxtTargets.end()) return false;
    const auto index = static_cast<std::size_t>(it - kDxtTargets.begin());
    const auto name = QueryUnsigned(kDxtBindings[index]);
    RequireNoError("DXT1 texture binding");
    std::scoped_lock lock(dxt1_swizzles_->mutex);
    const auto& textures = dxt1_swizzles_->textures;
    const auto found = textures.find(name);
    const auto mask = !name ? default_dxt1_[index].alpha_mask : found != textures.end() ? found->second.alpha_mask : 0U;
    return (mask & (1U << (parameter - GL_TEXTURE_SWIZZLE_R))) != 0;
}

AngleFrame::Dxt1DrawScope::~Dxt1DrawScope() {
    for (const auto& binding : bindings) {
        glActiveTexture(binding.unit);
        glBindTexture(binding.target, binding.name);
    }
    glActiveTexture(active);
    glDeleteTextures(static_cast<GLsizei>(empty.size()), empty.data());
}

std::unique_ptr<AngleFrame::Dxt1DrawScope> AngleFrame::CheckDxt1Samplers() const {
    if (!dxt1_swizzles_) return {};
    const bool mixed_default = std::ranges::any_of(default_dxt1_, &Dxt1Texture::mixed);
    if (!mixed_default && !dxt1_swizzles_->mixed_count.load(std::memory_order_relaxed)) return {};

    // Only a mixed-format chain can need correction. A sampler can override
    // the filter independently on each unit, so use the actual bindings.
    std::scoped_lock lock(dxt1_swizzles_->mutex);
    const auto& textures = dxt1_swizzles_->textures;
    const auto active = QueryUnsigned(GL_ACTIVE_TEXTURE);
    GLint units = static_cast<GLint>(highest_texture_unit_) + 1;
    if (mixed_default) glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
    std::unique_ptr<Dxt1DrawScope> scope;
    for (GLint unit = 0; unit < units; ++unit) {
        const auto selector = GL_TEXTURE0 + static_cast<GLenum>(unit);
        if (units > 1) glActiveTexture(selector);
        for (std::size_t i = 0; i < kDxtTargets.size(); ++i) {
            const auto name = QueryUnsigned(kDxtBindings[i]);
            const auto it = textures.find(name);
            if (name && it == textures.end()) continue;
            const auto& state = name ? it->second : default_dxt1_[i];
            if (!state.mixed) continue;
            if (!state.mixed_faces) {
                GLint filter{};
                if (const auto sampler = QueryUnsigned(GL_SAMPLER_BINDING))
                    glGetSamplerParameteriv(sampler, GL_TEXTURE_MIN_FILTER, &filter);
                else
                    glGetTexParameteriv(kDxtTargets[i], GL_TEXTURE_MIN_FILTER, &filter);
                if (filter == GL_LINEAR || filter == GL_NEAREST) continue;
            }
            // Bind an undefined texture for this draw and let ANGLE implement
            // incomplete-texture sampling. Never replace the guest's mip data.
            if (!scope) {
                glActiveTexture(active);
                scope = std::make_unique<Dxt1DrawScope>();
                scope->active = active;
                glActiveTexture(selector);
            }
            if (!scope->empty[i]) glGenTextures(1, &scope->empty[i]);
            scope->bindings.push_back({selector, kDxtTargets[i], name});
            glBindTexture(kDxtTargets[i], scope->empty[i]);
        }
    }
    if (units > 1) glActiveTexture(active);
    RequireNoError("DXT1 mip completeness");
    return scope;
}

}  // namespace ogplay::gles
