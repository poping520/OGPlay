#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gles1_query.h"

namespace ogplay::base {
class Logger;
}

namespace ogplay::runtime::detail {

inline constexpr std::uint32_t kGles1VertexArray = 0x8074U;
inline constexpr std::uint32_t kGles1NormalArray = 0x8075U;
inline constexpr std::uint32_t kGles1ColorArray = 0x8076U;
inline constexpr std::uint32_t kGles1TextureCoordArray = 0x8078U;
inline constexpr std::uint32_t kGles1MatrixIndexArray = 0x8844U;
inline constexpr std::uint32_t kGles1WeightArray = 0x86ADU;
inline constexpr std::uint32_t kGles1PointSizeArray = 0x898AU;
inline constexpr std::size_t kGles1MaximumDrawTextureUnits = 2U;

struct Gles1ClientArray final {
    std::int32_t size{};
    std::uint32_t type{};
    std::int32_t stride{};
    std::uint32_t pointer{};
    std::uint32_t buffer{};
    bool enabled{};
};

class AndroidBoundaryGles1DrawState final {
public:
    explicit AndroidBoundaryGles1DrawState(bool allow_single_stage_texcoord_fallback = true,
                                           base::Logger* logger = nullptr);
    void Reset() noexcept;

    [[nodiscard]] std::size_t UniformUploadCountForTesting() const noexcept { return uniform_uploads_; }
    void SetEnabled(std::uint32_t array, std::uint32_t client_texture,
                    bool enabled);
    void SetPointer(std::uint32_t array, std::uint32_t client_texture,
                    std::int32_t size, std::uint32_t type,
                    std::int32_t stride, std::uint32_t pointer,
                    std::uint32_t buffer);
    [[nodiscard]] Gles1ClientArray PreparePointer(
        std::uint32_t array, std::uint32_t client_texture,
        std::int32_t size, std::uint32_t type, std::int32_t stride,
        std::uint32_t pointer, std::uint32_t buffer) const;
    void CommitPointer(std::uint32_t array, std::uint32_t client_texture,
                       Gles1ClientArray pointer);
    [[nodiscard]] const Gles1ClientArray& Array(
        std::uint32_t array, std::uint32_t client_texture) const;
    void SetCurrentPaletteMatrix(std::uint32_t index);
    static void ValidateCurrentPaletteMatrix(std::uint32_t index);
    [[nodiscard]] std::uint32_t CurrentPaletteMatrix() const noexcept;
    [[nodiscard]] std::array<std::uint32_t,
                             kGles1MaximumDrawTextureUnits>
    ResolveTextureCoordinateUnits(
        std::span<const std::uint32_t> texture_units) const;

    void DrawArrays(gles::AngleFrame& frame,
                    const AndroidBoundaryGles1State& core,
                    const AndroidBoundaryGles1LegacyState& legacy,
                    memory::AddressSpace& address_space, std::uint32_t mode,
                    std::int32_t first, std::int32_t count,
                    std::uint64_t thread_id);
    void DrawTexture(gles::AngleFrame& frame, const AndroidBoundaryGles1State& core,
                     const AndroidBoundaryGles1LegacyState& legacy, const std::array<float, 5>& rectangle);
    void DrawElements(gles::AngleFrame& frame,
                      const AndroidBoundaryGles1State& core,
                      const AndroidBoundaryGles1LegacyState& legacy,
                      memory::AddressSpace& address_space, std::uint32_t mode,
                      std::int32_t count, std::uint32_t type,
                      std::uint32_t indices, std::uint64_t thread_id);

private:
    template <class T>
    struct Uniform final {
        std::int32_t location{-1};
        std::optional<T> uploaded;
    };

    using Vector = std::array<float, 4>;
    using MatrixColumns = std::array<Uniform<Vector>, 4>;

    struct MaterialUniforms final {
        Uniform<Vector> ambient;
        Uniform<Vector> diffuse;
        Uniform<Vector> specular;
        Uniform<Vector> emission;
        Uniform<float> shininess;
    };

    struct LightUniforms final {
        Uniform<float> enabled;
        Uniform<Vector> ambient;
        Uniform<Vector> diffuse;
        Uniform<Vector> specular;
        Uniform<Vector> position;
        Uniform<Vector> spot_direction;
        Uniform<Vector> attenuation;
        Uniform<float> spot_exponent;
        Uniform<float> spot_cutoff_cos;
    };

    struct ClipUniforms final {
        Uniform<Vector> plane;
        Uniform<float> enabled;
    };

    struct StageUniforms final {
        Uniform<float> texture_enabled;
        Uniform<std::int32_t> texture_environment;
        Uniform<std::int32_t> texture_format;
        Uniform<Vector> environment_color;
        Uniform<std::int32_t> combine_rgb;
        Uniform<std::int32_t> combine_alpha;
        Uniform<float> rgb_scale;
        Uniform<float> alpha_scale;
        Uniform<std::int32_t> sampler;
        MatrixColumns matrix;
        std::array<Uniform<std::int32_t>, 3> source_rgb;
        std::array<Uniform<std::int32_t>, 3> source_alpha;
        std::array<Uniform<std::int32_t>, 3> operand_rgb;
        std::array<Uniform<std::int32_t>, 3> operand_alpha;
    };

    struct Program final {
        std::uint32_t name{};
        std::array<std::int32_t, 4U + kGles1MaximumDrawTextureUnits> attributes{};
        MatrixColumns modelview, projection;
        MaterialUniforms front, back;
        std::array<LightUniforms, 8> lights;
        std::array<ClipUniforms, 6> clips;
        std::array<StageUniforms, kGles1MaximumDrawTextureUnits> stages;
        Uniform<std::array<float, 9>> normal_matrix;
        Uniform<Vector> current_color;
        Uniform<Vector> current_normal;
        Uniform<Vector> global_ambient;
        Uniform<float> light_model_two_side;
        Uniform<float> color_material;
        Uniform<float> normalize_normal;
        Uniform<float> rescale_normal;
        Uniform<float> has_color;
        Uniform<float> has_normal;
        Uniform<float> has_point_size;
        Uniform<float> lighting;
        Uniform<float> point_size;
        Uniform<float> point_size_min;
        Uniform<float> point_size_max;
        Uniform<Vector> point_distance_attenuation;
        Uniform<float> fog_enabled;
        Uniform<std::int32_t> fog_mode;
        Uniform<float> fog_density;
        Uniform<float> fog_start;
        Uniform<float> fog_end;
        Uniform<Vector> fog_color;
        Uniform<float> alpha_enabled;
        Uniform<std::int32_t> alpha_function;
        Uniform<float> alpha_reference;
        std::array<std::uint32_t, 5U + kGles1MaximumDrawTextureUnits> buffers{};
    };

    [[nodiscard]] static std::uint64_t ArrayKey(
        std::uint32_t array, std::uint32_t client_texture) noexcept;
    [[nodiscard]] std::vector<std::uint32_t>
    DrawTextureUnits(const gles::AngleFrame& frame, const AndroidBoundaryGles1State& core, bool only_2d = false);
    [[nodiscard]] Program& EnsureProgram(
        gles::AngleFrame& frame,
        const std::array<std::uint32_t, kGles1MaximumDrawTextureUnits>&
            sampled_targets);
    void PrepareArrays(gles::AngleFrame& frame, const Program& program,
                       const AndroidBoundaryGles1State& core,
                       const AndroidBoundaryGles1LegacyState& legacy,
                       memory::AddressSpace& address_space,
                       std::span<const std::uint32_t> texture_units,
                       std::uint32_t maximum_index, std::uint64_t thread_id,
                       std::span<const std::uint32_t> flat_vertices = {},
                       std::span<const std::uint32_t> flat_provoking = {});
    void ApplyUniforms(gles::AngleFrame& frame, Program& program, const AndroidBoundaryGles1State& core,
                       const AndroidBoundaryGles1LegacyState& legacy, std::span<const std::uint32_t> texture_units,
                       const std::array<std::uint32_t, kGles1MaximumDrawTextureUnits>& sampled_targets,
                       std::optional<float> draw_depth = std::nullopt);

    std::map<std::uint64_t, Gles1ClientArray> arrays_;
    // Fixed-function programs are specialized per stage sampler type: a cube
    // map stage needs samplerCube/textureCube and a vec3 texcoord varying.
    std::array<Program, 1U << kGles1MaximumDrawTextureUnits> programs_;
    std::array<std::vector<std::byte>,
               4U + kGles1MaximumDrawTextureUnits>
        client_array_staging_;
    std::vector<std::byte> element_staging_;
    std::vector<std::uint16_t> draw_array_indices_;
    std::vector<std::uint32_t> flat_vertices_;
    std::vector<std::uint32_t> flat_provoking_;
    std::size_t uniform_uploads_{};
    std::uint32_t current_palette_matrix_{};
    bool allow_single_stage_texcoord_fallback_{true};
    base::Logger* logger_{};
    bool warned_singular_modelview_{};
    std::set<std::pair<std::uint32_t, std::uint32_t>> warned_incomplete_textures_;
};

[[nodiscard]] std::optional<bool> Gles1ClientStateEnabled(
    std::uint32_t capability, const AndroidBoundaryGles1DrawState& draw,
    const AndroidBoundaryGles1LegacyState& legacy);
[[nodiscard]] std::optional<std::int32_t> Gles1ClientArrayInteger(
    std::uint32_t pname, const AndroidBoundaryGles1DrawState& draw,
    const AndroidBoundaryGles1LegacyState& legacy);

void BindAndroidBoundaryGles1Draw(
    gles::GlesDispatchTable& dispatch,
    gles::GlesDispatchTable& extensions,
    AndroidBoundaryGles1DrawState& draw,
    AndroidBoundaryGles1State& core,
    AndroidBoundaryGles1LegacyState& legacy,
    memory::AddressSpace& address_space,
    AndroidBoundaryFrameResolver require_frame);

}  // namespace ogplay::runtime::detail
