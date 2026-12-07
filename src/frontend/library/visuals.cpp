#include "ogplay/app/apk_visuals.h"
#include "ogplay/app/library.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string_view>

#include <stb_image_write.h>

#include "ogplay/loader/apk.h"
#include "ogplay/loader/apk_manifest.h"
#include "ogplay/loader/resources.h"
#include "ogplay/runtime/raster/image_decode.h"

namespace ogplay::app {
namespace {

struct PngOutput final {
    std::vector<std::byte> bytes;
    bool failed{};
};

void AppendPngBytes(void* context, void* data, const int size) noexcept {
    auto& output = *static_cast<PngOutput*>(context);
    if (output.failed || data == nullptr || size <= 0) return;
    try {
        const auto* begin = static_cast<const std::byte*>(data);
        output.bytes.insert(output.bytes.end(), begin, begin + size);
    } catch (...) {
        output.failed = true;
    }
}

[[nodiscard]] bool SupportedPngPath(const std::string_view path) {
    return path.ends_with(".png") && !path.ends_with(".9.png");
}

[[nodiscard]] bool ContainsControlCharacters(const std::string_view text) {
    return std::any_of(text.begin(), text.end(), [](const char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x20U || byte == 0x7fU;
    });
}

// Square icon at the source's own size up to kLauncherIconMaxSize: the view scales it
// once, so upscaling here would only add a second resample.
[[nodiscard]] std::vector<std::byte> NormalizeIcon(const std::span<const std::byte> encoded) {
    const auto decoded = runtime::DecodeImageToArgb(encoded);
    if (!decoded.has_value() || decoded->width == 0 || decoded->height == 0) return {};

    auto width = static_cast<std::uint32_t>(decoded->width);
    auto height = static_cast<std::uint32_t>(decoded->height);
    const auto target = std::min(std::max(width, height), kLauncherIconMaxSize);
    std::vector<std::uint32_t> resized(decoded->argb.begin(), decoded->argb.end());
    // Halving first keeps a large reduction from skipping source pixels (bilinear
    // at exactly 2:1 averages each 2x2 block).
    while (width >= target * 2U && height >= target * 2U) {
        resized = ResizeArgbBilinear(resized, width, height, width / 2U, height / 2U);
        width /= 2U;
        height /= 2U;
    }
    if (width != target || height != target) resized = ResizeArgbBilinear(resized, width, height, target, target);
    const auto side = static_cast<std::size_t>(target);
    std::vector<std::uint8_t> rgba(side * side * 4U);
    for (std::size_t y = 0; y < side; ++y) {
        for (std::size_t x = 0; x < side; ++x) {
            const auto argb = resized[y * side + x];
            const auto destination = (y * side + x) * 4U;
            rgba[destination] = static_cast<std::uint8_t>(argb >> 16U);
            rgba[destination + 1U] = static_cast<std::uint8_t>(argb >> 8U);
            rgba[destination + 2U] = static_cast<std::uint8_t>(argb);
            rgba[destination + 3U] = static_cast<std::uint8_t>(argb >> 24U);
        }
    }

    PngOutput output;
    const auto encoded_ok =
        stbi_write_png_to_func(AppendPngBytes, &output, static_cast<int>(target), static_cast<int>(target), 4,
                               rgba.data(), static_cast<int>(target * 4U));
    if (encoded_ok == 0 || output.failed) return {};
    return output.bytes;
}

// PNG width x height from the IHDR chunk, without decoding; 0 for anything else.
[[nodiscard]] std::uint64_t PngArea(const std::span<const std::byte> bytes) {
    constexpr std::array<std::uint8_t, 8> signature{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (bytes.size() < 24) return 0;
    for (std::size_t index = 0; index < signature.size(); ++index)
        if (std::to_integer<std::uint8_t>(bytes[index]) != signature[index]) return 0;
    const auto be32 = [&](const std::size_t offset) {
        std::uint32_t value{};
        for (std::size_t index = 0; index < 4; ++index)
            value = (value << 8U) | std::to_integer<std::uint32_t>(bytes[offset + index]);
        return value;
    };
    return static_cast<std::uint64_t>(be32(16)) * be32(20);
}

// A resource configuration's locale as the BCP 47 tag instance.toml stores ("zh-TW", "zh-Hant-TW", "es-419",
// "fil"): empty for no locale, "?" for one the tag cannot carry (a variant such as b+de+1996).
[[nodiscard]] std::string LibraryLocale(const loader::resources::ResTable_config& config) {
    // Three-letter languages and numeric regions are packed into two bytes with the top bit set
    // (ResourceTypes.cpp unpackLanguageOrRegion).
    const auto unpack = [](const char packed[2], const unsigned base) {
        const unsigned first = static_cast<unsigned char>(packed[0]), second = static_cast<unsigned char>(packed[1]);
        if (first == 0) return std::string();
        if ((first & 0x80U) == 0) return std::string{packed[0], packed[1]};
        return std::string{static_cast<char>(base + (second & 0x1fU)),
                           static_cast<char>(base + (((second & 0xe0U) >> 5U) | ((first & 0x03U) << 3U))),
                           static_cast<char>(base + ((first & 0x7cU) >> 2U))};
    };
    auto language = unpack(config.language, unsigned{'a'});
    if (language.empty()) return {};
    if (config.localeVariant[0] != 0) return "?";
    // Android keeps the pre-ISO codes for Indonesian, Hebrew and Yiddish in resources.
    if (language == "in") language = "id";
    if (language == "iw") language = "he";
    if (language == "ji") language = "yi";
    std::string tag = language;
    if (config.localeScript[0] != 0) tag.append("-").append(config.localeScript, 4);
    if (const auto region = unpack(config.country, unsigned{'0'}); !region.empty()) tag.append("-").append(region);
    return tag;
}

struct LibraryResource {
    std::uint32_t resource_id{};
    std::optional<std::string> string_value;
    std::string locale;
    std::uint16_t density{};
    std::uint16_t sdk_version{};
};

struct LibraryResources {
    std::string package_name;
    std::optional<std::uint32_t> icon_id;
    std::vector<LibraryResource> entries;

    const LibraryResource* FindById(std::uint32_t id) const {
        for (const auto& entry : entries)
            if (entry.resource_id == id) return &entry;
        return nullptr;
    }
};

[[nodiscard]] std::optional<std::uint32_t> ResolveIconId(const loader::resources::ResTable& table, std::uint32_t id) {
    // Bound reference traversal so cycles fall back to a missing icon.
    for (unsigned hops = 0; hops <= 20; ++hops) {
        if (id == 0 || (id >> 24U) == 0x01U) return std::nullopt;
        const auto resource = table.getResource(id);
        if (!resource.has_value()) {
            // The drawable may only exist outside the table's current configuration.
            return table.getResourceName(id) ? std::optional(id) : std::nullopt;
        }
        if (resource->value.type != 0x01U) return id;
        id = resource->value.data;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<LibraryResources> ReadResources(const std::span<const std::byte> apk_bytes,
                                                            const loader::ApkArchive& archive,
                                                            std::optional<std::uint32_t> label,
                                                            std::optional<std::uint32_t> icon) {
    try {
        auto bytes =
            std::make_shared<const std::vector<std::byte>>(loader::ReadApkEntry(apk_bytes, archive, "resources.arsc"));
        loader::resources::ResTable table;
        table.add(std::make_shared<loader::resources::ResTableData>(
                      loader::resources::Source{bytes, *bytes, "resources.arsc", {}}),
                  1);
        table.setParameters(loader::resources::HostQueryConfiguration());
        LibraryResources result;
        const auto packages = table.packageNames();
        // Preserve the established archive package gate, including secondary
        // packages with no entries.
        if (!packages.empty()) result.package_name = packages.back();
        if (icon.has_value()) result.icon_id = ResolveIconId(table, *icon);
        table.forEachVariant([&](const loader::resources::ResourceVariant& variant) {
            if (variant.id != label && variant.id != result.icon_id) return;
            auto locale = LibraryLocale(variant.config);
            std::optional<std::string> text;
            if (!variant.complex && variant.value.type == 3) text = table.strings(1).stringAt(variant.value.data);
            result.entries.push_back(
                {variant.id, std::move(text), std::move(locale), variant.config.density, variant.config.sdkVersion});
        });
        return result;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace

std::vector<std::uint32_t> ResizeArgbBilinear(const std::span<const std::uint32_t> source,
                                              const std::uint32_t source_width, const std::uint32_t source_height,
                                              const std::uint32_t destination_width,
                                              const std::uint32_t destination_height) {
    const auto source_pixels = static_cast<std::uint64_t>(source_width) * static_cast<std::uint64_t>(source_height);
    if (source_width == 0 || source_height == 0 || destination_width == 0 || destination_height == 0 ||
        source_pixels != source.size()) {
        throw std::invalid_argument("ARGB resize dimensions are invalid");
    }
    std::vector<std::uint32_t> result(static_cast<std::size_t>(destination_width) * destination_height);
    const auto channel = [](const std::uint32_t pixel, const unsigned shift) {
        return static_cast<float>((pixel >> shift) & 0xffU);
    };
    for (std::uint32_t y = 0; y < destination_height; ++y) {
        const auto source_y = std::clamp((static_cast<float>(y) + 0.5F) * static_cast<float>(source_height) /
                                                 static_cast<float>(destination_height) -
                                             0.5F,
                                         0.0F, static_cast<float>(source_height - 1U));
        const auto y0 = static_cast<std::uint32_t>(std::floor(source_y));
        const auto y1 = std::min(y0 + 1U, source_height - 1U);
        const auto fy = source_y - static_cast<float>(y0);
        for (std::uint32_t x = 0; x < destination_width; ++x) {
            const auto source_x = std::clamp((static_cast<float>(x) + 0.5F) * static_cast<float>(source_width) /
                                                     static_cast<float>(destination_width) -
                                                 0.5F,
                                             0.0F, static_cast<float>(source_width - 1U));
            const auto x0 = static_cast<std::uint32_t>(std::floor(source_x));
            const auto x1 = std::min(x0 + 1U, source_width - 1U);
            const auto fx = source_x - static_cast<float>(x0);
            const auto top_left = source[static_cast<std::size_t>(y0) * source_width + x0];
            const auto top_right = source[static_cast<std::size_t>(y0) * source_width + x1];
            const auto bottom_left = source[static_cast<std::size_t>(y1) * source_width + x0];
            const auto bottom_right = source[static_cast<std::size_t>(y1) * source_width + x1];
            std::uint32_t pixel{};
            for (const auto shift : {24U, 16U, 8U, 0U}) {
                const auto top = channel(top_left, shift) * (1.0F - fx) + channel(top_right, shift) * fx;
                const auto bottom = channel(bottom_left, shift) * (1.0F - fx) + channel(bottom_right, shift) * fx;
                const auto value = static_cast<std::uint32_t>(std::lround(top * (1.0F - fy) + bottom * fy));
                pixel |= value << shift;
            }
            result[static_cast<std::size_t>(y) * destination_width + x] = pixel;
        }
    }
    return result;
}

bool ApkApplicationVisuals::Used(const ApplicationVisualFallback fallback) const noexcept {
    return std::find(fallbacks.begin(), fallbacks.end(), fallback) != fallbacks.end();
}

ApkApplicationVisuals ExtractApkApplicationVisuals(const std::span<const std::byte> apk_bytes) {
    const auto archive = loader::ParseApkArchive(apk_bytes);
    ApkApplicationVisuals result;
    const auto manifest = loader::ReadAndroidManifest(apk_bytes, archive);
    result.manifest = {manifest.package, manifest.version_code, manifest.version_name, manifest.min_sdk,
                       manifest.target_sdk};
    result.display_name = result.manifest.package;

    const auto label_is_reference =
        manifest.application_label.has_value() && std::holds_alternative<std::uint32_t>(*manifest.application_label);
    const auto needs_resources = manifest.application_icon.has_value() || label_is_reference;
    const auto label_id =
        label_is_reference ? std::optional(std::get<std::uint32_t>(*manifest.application_label)) : std::nullopt;
    auto resources = needs_resources ? ReadResources(apk_bytes, archive, label_id, manifest.application_icon)
                                     : std::optional<LibraryResources>{};
    if (resources.has_value() && resources->package_name != result.manifest.package) {
        resources.reset();
    }

    if (!manifest.application_label.has_value()) {
        result.fallbacks.push_back(ApplicationVisualFallback::label_attribute_missing);
    } else if (std::holds_alternative<std::string>(*manifest.application_label)) {
        const auto& literal = std::get<std::string>(*manifest.application_label);
        if (literal.empty()) {
            result.fallbacks.push_back(ApplicationVisualFallback::label_literal_empty);
        } else {
            result.display_name = literal;
        }
    } else if (!resources.has_value()) {
        result.fallbacks.push_back(ApplicationVisualFallback::label_resources_unavailable);
    } else {
        const auto resource_id = std::get<std::uint32_t>(*manifest.application_label);
        const auto* entry = resources->FindById(resource_id);
        for (const auto& candidate : resources->entries) {
            if (candidate.resource_id != resource_id) continue;
            if (candidate.locale.empty()) {
                entry = &candidate;
            } else if (IsLibraryLocaleTag(candidate.locale) && candidate.string_value.has_value() &&
                       !candidate.string_value->empty() && !ContainsControlCharacters(*candidate.string_value)) {
                result.localized_names.emplace(candidate.locale, *candidate.string_value);
            }
        }
        if (entry == nullptr || !entry->string_value.has_value() || entry->string_value->empty()) {
            result.fallbacks.push_back(ApplicationVisualFallback::label_resource_missing);
        } else {
            result.display_name = *entry->string_value;
        }
    }
    if (ContainsControlCharacters(result.display_name)) {
        result.display_name = result.manifest.package;
        result.fallbacks.push_back(ApplicationVisualFallback::label_control_characters);
    }

    if (!manifest.application_icon.has_value()) {
        result.fallbacks.push_back(ApplicationVisualFallback::icon_attribute_missing);
        return result;
    }
    if (!resources.has_value()) {
        result.fallbacks.push_back(ApplicationVisualFallback::icon_resources_unavailable);
        return result;
    }
    // Across API-compatible configurations, the next largest PNG is tried if decoding fails.
    const auto max_sdk_version = loader::resources::HostQueryConfiguration().sdkVersion;
    std::vector<const LibraryResource*> configurations;
    for (const auto& entry : resources->entries) {
        if (entry.resource_id == resources->icon_id && entry.sdk_version <= max_sdk_version && entry.string_value) {
            configurations.push_back(&entry);
        }
    }
    if (configurations.empty()) {
        result.fallbacks.push_back(ApplicationVisualFallback::icon_resource_missing);
        return result;
    }

    struct Candidate final {
        std::uint64_t area{};
        std::uint16_t density{};
        std::vector<std::byte> bytes;
    };

    std::vector<Candidate> candidates;
    bool supported{};
    for (const auto* entry : configurations) {
        if (!SupportedPngPath(*entry->string_value)) continue;
        supported = true;
        try {
            auto bytes = loader::ReadApkEntry(apk_bytes, archive, *entry->string_value);
            candidates.push_back({PngArea(bytes), entry->density, std::move(bytes)});
        } catch (const std::exception&) {
            // another density may still be readable
        }
    }
    if (!supported) {
        result.fallbacks.push_back(ApplicationVisualFallback::icon_path_unsupported);
        return result;
    }
    if (candidates.empty()) {
        result.fallbacks.push_back(ApplicationVisualFallback::icon_entry_unavailable);
        return result;
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
        return left.area != right.area ? left.area > right.area : left.density > right.density;
    });
    for (const auto& candidate : candidates) {
        result.icon_png = NormalizeIcon(candidate.bytes);
        if (!result.icon_png.empty()) break;
    }
    if (result.icon_png.empty()) {
        result.fallbacks.push_back(ApplicationVisualFallback::icon_decode_failed);
    }
    return result;
}

}  // namespace ogplay::app
