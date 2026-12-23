#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace ogplay::gles {

enum class CompressedTextureFamily : std::uint8_t { all, atc, pvrtc, s3tc };

[[nodiscard]] constexpr std::string_view CompressedTextureFamilyName(
    const CompressedTextureFamily family) noexcept {
    switch (family) {
    case CompressedTextureFamily::all: return "all";
    case CompressedTextureFamily::atc: return "atc";
    case CompressedTextureFamily::pvrtc: return "pvrtc";
    case CompressedTextureFamily::s3tc: return "s3tc";
    }
    return "invalid";
}

inline constexpr std::string_view kEtc1Extension{"GL_OES_compressed_ETC1_RGB8_texture"};
inline constexpr std::string_view kPvrtcExtension{"GL_IMG_texture_compression_pvrtc"};
inline constexpr std::string_view kAtcExtension{"GL_AMD_compressed_ATC_texture"};
inline constexpr std::string_view kDxt1Extension{"GL_EXT_texture_compression_dxt1"};
inline constexpr std::string_view kS3tcExtension{"GL_EXT_texture_compression_s3tc"};
inline constexpr std::string_view kAstcLdrExtension{"GL_KHR_texture_compression_astc_ldr"};
inline constexpr std::string_view kPalettedExtension{"GL_OES_compressed_paletted_texture"};
inline constexpr std::string_view kAstcHdrExtension{"GL_KHR_texture_compression_astc_hdr"};

// Names applications use to declare S3TC resources; all of them select the s3tc family.
[[nodiscard]] constexpr bool IsS3tcDeclaration(const std::string_view extension) noexcept {
    return extension == kDxt1Extension || extension == kS3tcExtension ||
           extension == "GL_EXT_texture_compression_dxt3" || extension == "GL_EXT_texture_compression_dxt5" ||
           extension == "GL_NV_texture_compression_s3tc";
}

// The vendor family is exclusive; ASTC is cross-vendor, so it is announced next to
// any family, and only to applications that declare it.
struct CompressedTexturePolicy final {
    CompressedTextureFamily family{CompressedTextureFamily::all};
    bool astc{};

    constexpr CompressedTexturePolicy() noexcept = default;

    constexpr CompressedTexturePolicy(const CompressedTextureFamily vendor, const bool declares_astc = false) noexcept
        : family(vendor), astc(declares_astc) {}

    [[nodiscard]] constexpr bool operator==(const CompressedTexturePolicy&) const noexcept = default;
};

struct CompressedTextureCapabilities final {
    CompressedTexturePolicy policy;
    std::vector<std::int32_t> native_formats;
    std::vector<std::int32_t> software_formats;
    std::vector<std::int32_t> available_formats;
    std::vector<std::int32_t> formats;
    // What GLES2 and later contexts announce, and what GLES1 contexts announce.
    // Every format of an extension listed here is in `formats`.
    std::vector<std::string_view> extensions, gles1_extensions;
};

[[nodiscard]] CompressedTextureCapabilities
BuildCompressedTextureCapabilities(std::span<const std::int32_t> native_formats, CompressedTexturePolicy policy,
                                   int client_version);

}  // namespace ogplay::gles
