#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ogplay/app/library.h"
#include "ogplay/app/apk_visuals.h"
#include "ogplay/app/running_icon.h"

namespace {

void Push16(std::vector<std::byte>& out, const std::uint16_t value) {
    out.push_back(static_cast<std::byte>(value));
    out.push_back(static_cast<std::byte>(value >> 8U));
}

void Push32(std::vector<std::byte>& out, const std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::byte>(value >> shift));
    }
}

void Patch32(std::vector<std::byte>& out, const std::size_t offset, const std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        out[offset + shift / 8U] = static_cast<std::byte>(value >> shift);
    }
}

void PushText(std::vector<std::byte>& out, const std::string_view text) {
    for (const char value : text)
        out.push_back(static_cast<std::byte>(value));
}

std::uint32_t Crc32(const std::span<const std::byte> bytes) {
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : bytes) {
        crc ^= std::to_integer<std::uint8_t>(byte);
        for (unsigned bit = 0; bit < 8; ++bit) {
            const auto mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0xedb88320U & mask);
        }
    }
    return ~crc;
}

using ZipFile = std::pair<std::string, std::vector<std::byte>>;

std::vector<std::byte> StoredZip(const std::vector<ZipFile>& files) {
    struct Central final {
        std::string name;
        std::uint32_t crc{};
        std::uint32_t size{};
        std::uint32_t offset{};
    };

    std::vector<std::byte> result;
    std::vector<Central> central;
    for (const auto& [name, data] : files) {
        const auto offset = static_cast<std::uint32_t>(result.size());
        const auto crc = Crc32(data);
        Push32(result, 0x04034b50);
        Push16(result, 20);
        Push16(result, 0);
        Push16(result, 0);
        Push16(result, 0);
        Push16(result, 0);
        Push32(result, crc);
        Push32(result, static_cast<std::uint32_t>(data.size()));
        Push32(result, static_cast<std::uint32_t>(data.size()));
        Push16(result, static_cast<std::uint16_t>(name.size()));
        Push16(result, 0);
        PushText(result, name);
        result.insert(result.end(), data.begin(), data.end());
        central.push_back({name, crc, static_cast<std::uint32_t>(data.size()), offset});
    }
    const auto central_offset = static_cast<std::uint32_t>(result.size());
    for (const auto& entry : central) {
        Push32(result, 0x02014b50);
        Push16(result, 20);
        Push16(result, 20);
        Push16(result, 0);
        Push16(result, 0);
        Push16(result, 0);
        Push16(result, 0);
        Push32(result, entry.crc);
        Push32(result, entry.size);
        Push32(result, entry.size);
        Push16(result, static_cast<std::uint16_t>(entry.name.size()));
        Push16(result, 0);
        Push16(result, 0);
        Push16(result, 0);
        Push16(result, 0);
        Push32(result, 0);
        Push32(result, entry.offset);
        PushText(result, entry.name);
    }
    const auto central_size = static_cast<std::uint32_t>(result.size()) - central_offset;
    Push32(result, 0x06054b50);
    Push16(result, 0);
    Push16(result, 0);
    Push16(result, static_cast<std::uint16_t>(central.size()));
    Push16(result, static_cast<std::uint16_t>(central.size()));
    Push32(result, central_size);
    Push32(result, central_offset);
    Push16(result, 0);
    return result;
}

std::vector<std::byte> Utf8Pool(const std::vector<std::string>& strings) {
    std::vector<std::byte> data;
    std::vector<std::uint32_t> offsets;
    for (const auto& value : strings) {
        offsets.push_back(static_cast<std::uint32_t>(data.size()));
        std::size_t units{};
        for (const char byte : value) {
            const auto lead = static_cast<std::uint8_t>(byte);
            if ((lead & 0xc0U) != 0x80U) units += lead >= 0xf0U ? 2U : 1U;
        }
        REQUIRE(value.size() < 128);
        data.push_back(static_cast<std::byte>(units));
        data.push_back(static_cast<std::byte>(value.size()));
        PushText(data, value);
        data.push_back(std::byte{0});
    }
    while (data.size() % 4U != 0)
        data.push_back(std::byte{0});
    std::vector<std::byte> pool;
    Push16(pool, 0x0001);
    Push16(pool, 28);
    Push32(pool, 0);
    Push32(pool, static_cast<std::uint32_t>(strings.size()));
    Push32(pool, 0);
    Push32(pool, 0x100);
    Push32(pool, 0);
    Push32(pool, 0);
    for (const auto offset : offsets)
        Push32(pool, offset);
    Patch32(pool, 20, static_cast<std::uint32_t>(pool.size()));
    pool.insert(pool.end(), data.begin(), data.end());
    Patch32(pool, 4, static_cast<std::uint32_t>(pool.size()));
    return pool;
}

struct XmlAttribute final {
    std::uint32_t name{};
    std::uint32_t raw{0xffffffffU};
    std::uint8_t type{};
    std::uint32_t data{};
    std::uint32_t namespace_index{0xffffffffU};
};

std::vector<std::byte> StartElement(const std::uint32_t name, const std::vector<XmlAttribute>& attributes) {
    std::vector<std::byte> chunk;
    Push16(chunk, 0x0102);
    Push16(chunk, 16);
    Push32(chunk, static_cast<std::uint32_t>(36U + attributes.size() * 20U));
    Push32(chunk, 1);
    Push32(chunk, 0xffffffffU);
    Push32(chunk, 0xffffffffU);
    Push32(chunk, name);
    Push16(chunk, 20);
    Push16(chunk, 20);
    Push16(chunk, static_cast<std::uint16_t>(attributes.size()));
    Push16(chunk, 0);
    Push16(chunk, 0);
    Push16(chunk, 0);
    for (const auto& attribute : attributes) {
        Push32(chunk, attribute.namespace_index);
        Push32(chunk, attribute.name);
        Push32(chunk, attribute.raw);
        Push16(chunk, 8);
        chunk.push_back(std::byte{0});
        chunk.push_back(static_cast<std::byte>(attribute.type));
        Push32(chunk, attribute.data);
    }
    return chunk;
}

std::vector<std::byte> EndElement(const std::uint32_t name) {
    std::vector<std::byte> chunk;
    Push16(chunk, 0x0103);
    Push16(chunk, 16);
    Push32(chunk, 24);
    Push32(chunk, 1);
    Push32(chunk, 0xffffffffU);
    Push32(chunk, 0xffffffffU);
    Push32(chunk, name);
    return chunk;
}

void Append(std::vector<std::byte>& out, const std::vector<std::byte>& value) {
    out.insert(out.end(), value.begin(), value.end());
}

std::vector<std::byte> Manifest(const bool visuals, const bool literal_label = false,
                                const std::uint32_t icon_id = 0x7f010000U, const std::uint32_t label_id = 0x7f010001U,
                                const std::string_view literal = "Example Game") {
    const std::vector<std::string> strings{"manifest",
                                           "package",
                                           "versionCode",
                                           "application",
                                           "icon",
                                           "label",
                                           "org.example.game",
                                           std::string(literal),
                                           "http://schemas.android.com/apk/res/android"};
    std::vector<std::byte> result;
    Push16(result, 0x0003);
    Push16(result, 8);
    Push32(result, 0);
    Append(result, Utf8Pool(strings));
    Append(result, StartElement(0, {{1, 6, 0x03, 6}, {2, 0xffffffffU, 0x10, 7, 8}}));
    std::vector<XmlAttribute> attributes;
    if (visuals) {
        attributes.push_back({4, 0xffffffffU, 0x01, icon_id, 8});
        attributes.push_back(literal_label ? XmlAttribute{5, 7, 0x03, 7, 8}
                                           : XmlAttribute{5, 0xffffffffU, 0x01, label_id, 8});
    }
    Append(result, StartElement(3, attributes));
    Append(result, EndElement(3));
    Append(result, EndElement(0));
    Patch32(result, 4, static_cast<std::uint32_t>(result.size()));
    return result;
}

std::vector<std::byte> Resources(const std::string& icon_path = "res/drawable/icon.png",
                                 const std::string& label = "Resource Game") {
    const auto global = Utf8Pool({icon_path, label});
    const auto type_pool = Utf8Pool({"drawable"});
    const auto key_pool = Utf8Pool({"icon", "app_name"});

    std::vector<std::byte> type;
    Push16(type, 0x0201);
    Push16(type, 56);
    Push32(type, 0);
    type.push_back(std::byte{1});
    type.push_back(std::byte{0});
    Push16(type, 0);
    Push32(type, 2);
    Push32(type, 0);
    Push32(type, 36);
    for (int index = 0; index < 32; ++index)
        type.push_back(std::byte{0});
    Push32(type, 0);
    Push32(type, 16);
    Patch32(type, 16, static_cast<std::uint32_t>(type.size()));
    for (std::uint32_t index = 0; index < 2; ++index) {
        Push16(type, 8);
        Push16(type, 0);
        Push32(type, index);
        Push16(type, 8);
        type.push_back(std::byte{0});
        type.push_back(std::byte{0x03});
        Push32(type, index);
    }
    Patch32(type, 4, static_cast<std::uint32_t>(type.size()));

    std::vector<std::byte> package;
    Push16(package, 0x0200);
    Push16(package, 288);
    Push32(package, 0);
    Push32(package, 0x7f);
    const std::string_view package_name = "org.example.game";
    for (std::size_t index = 0; index < 128; ++index) {
        Push16(package, index < package_name.size() ? static_cast<std::uint8_t>(package_name[index]) : 0);
    }
    const auto type_offset = package.size();
    Push32(package, 0);
    Push32(package, 0);
    const auto key_offset = package.size();
    Push32(package, 0);
    Push32(package, 0);
    while (package.size() < 288)
        package.push_back(std::byte{0});
    Patch32(package, type_offset, static_cast<std::uint32_t>(package.size()));
    Append(package, type_pool);
    Patch32(package, key_offset, static_cast<std::uint32_t>(package.size()));
    Append(package, key_pool);
    Append(package, type);
    Patch32(package, 4, static_cast<std::uint32_t>(package.size()));

    std::vector<std::byte> table;
    Push16(table, 0x0002);
    Push16(table, 12);
    Push32(table, 0);
    Push32(table, 1);
    Append(table, global);
    Append(table, package);
    Patch32(table, 4, static_cast<std::uint32_t>(table.size()));
    return table;
}

struct ResourceConfig final {
    std::uint16_t density{};
    std::string locale;  // ResTable_config language + country bytes, "" or "en" or "zhTW"
    std::string value;
    std::uint16_t sdk_version{};
    std::uint8_t orientation{};
    std::string script;   // API 21 localeScript, "Hant"
    std::string variant;  // API 21 localeVariant, "1996"
};

// Resource table with one entry per configuration for 0x7f010000 and an optional icon alias at 0x7f020000.
std::vector<std::byte> ConfigResources(const std::string& type_name, const std::string& key,
                                       const std::vector<ResourceConfig>& configs, const bool with_icon_alias = false) {
    std::vector<std::string> values;
    for (const auto& config : configs)
        values.push_back(config.value);
    const auto global = Utf8Pool(values);
    const auto type_pool = with_icon_alias ? Utf8Pool({type_name, "string"}) : Utf8Pool({type_name});
    const auto key_pool = with_icon_alias ? Utf8Pool({key, "icon_name"}) : Utf8Pool({key});
    std::vector<std::byte> types;
    const auto append_type = [&](const ResourceConfig& config, const std::byte type_id, const std::uint32_t key_index,
                                 const std::byte value_type, const std::uint32_t data) {
        std::vector<std::byte> type;
        Push16(type, 0x0201);
        Push16(type, 68);
        Push32(type, 0);
        type.push_back(type_id);
        type.push_back(std::byte{0});
        Push16(type, 0);
        Push32(type, 1);
        Push32(type, 0);
        Push32(type, 48);  // API 21 size, with localeScript at 36 and localeVariant at 40
        for (int byte = 0; byte < 44; ++byte)
            type.push_back(std::byte{0});
        for (std::size_t byte = 0; byte < config.locale.size(); ++byte)
            type[28 + byte] = static_cast<std::byte>(config.locale[byte]);
        type[32] = static_cast<std::byte>(config.orientation);
        type[34] = static_cast<std::byte>(config.density & 0xffU);
        type[35] = static_cast<std::byte>(config.density >> 8U);
        type[44] = static_cast<std::byte>(config.sdk_version & 0xffU);
        type[45] = static_cast<std::byte>(config.sdk_version >> 8U);
        for (std::size_t byte = 0; byte < config.script.size(); ++byte)
            type[56 + byte] = static_cast<std::byte>(config.script[byte]);
        for (std::size_t byte = 0; byte < config.variant.size(); ++byte)
            type[60 + byte] = static_cast<std::byte>(config.variant[byte]);
        Push32(type, 0);
        Patch32(type, 16, static_cast<std::uint32_t>(type.size()));
        Push16(type, 8);
        Push16(type, 0);
        Push32(type, key_index);
        Push16(type, 8);
        type.push_back(std::byte{0});
        type.push_back(value_type);
        Push32(type, data);
        Patch32(type, 4, static_cast<std::uint32_t>(type.size()));
        Append(types, type);
    };
    for (std::uint32_t index = 0; index < configs.size(); ++index)
        append_type(configs[index], std::byte{1}, 0, std::byte{0x03}, index);
    if (with_icon_alias) append_type({}, std::byte{2}, 1, std::byte{0x01}, 0x7f010000U);
    std::vector<std::byte> package;
    Push16(package, 0x0200);
    Push16(package, 288);
    Push32(package, 0);
    Push32(package, 0x7f);
    const std::string_view package_name = "org.example.game";
    for (std::size_t index = 0; index < 128; ++index) {
        Push16(package, index < package_name.size() ? static_cast<std::uint8_t>(package_name[index]) : 0);
    }
    const auto type_offset = package.size();
    Push32(package, 0);
    Push32(package, 0);
    const auto key_offset = package.size();
    Push32(package, 0);
    Push32(package, 0);
    while (package.size() < 288)
        package.push_back(std::byte{0});
    Patch32(package, type_offset, static_cast<std::uint32_t>(package.size()));
    Append(package, type_pool);
    Patch32(package, key_offset, static_cast<std::uint32_t>(package.size()));
    Append(package, key_pool);
    Append(package, types);
    Patch32(package, 4, static_cast<std::uint32_t>(package.size()));
    std::vector<std::byte> table;
    Push16(table, 0x0002);
    Push16(table, 12);
    Push32(table, 0);
    Push32(table, 1);
    Append(table, global);
    Append(table, package);
    Patch32(table, 4, static_cast<std::uint32_t>(table.size()));
    return table;
}

// Icon id 0x7f010000 per (density, path); the label stays a manifest literal.
std::vector<std::byte> DensityResources(const std::vector<std::pair<std::uint16_t, std::string>>& icons) {
    std::vector<ResourceConfig> configs;
    for (const auto& [density, path] : icons)
        configs.push_back({density, "", path});
    return ConfigResources("drawable", "icon", configs);
}

// Solid RGBA PNG of any size: zlib "stored" blocks keep the encoder a few lines long.
std::vector<std::byte> SolidPng(const std::uint32_t side, const std::array<std::uint8_t, 4> rgba) {
    std::vector<std::byte> raw;
    for (std::uint32_t y = 0; y < side; ++y) {
        raw.push_back(std::byte{0});
        for (std::uint32_t x = 0; x < side; ++x)
            for (const auto channel : rgba)
                raw.push_back(static_cast<std::byte>(channel));
    }
    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}};
    for (std::size_t offset = 0; offset < raw.size(); offset += 65535) {
        const auto length = static_cast<std::uint16_t>(std::min<std::size_t>(65535, raw.size() - offset));
        zlib.push_back(std::byte{offset + length == raw.size() ? std::uint8_t{1} : std::uint8_t{0}});
        Push16(zlib, length);
        Push16(zlib, static_cast<std::uint16_t>(~length));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
    }
    std::uint32_t a = 1, b = 0;
    for (const auto byte : raw) {
        a = (a + std::to_integer<std::uint32_t>(byte)) % 65521U;
        b = (b + a) % 65521U;
    }
    const auto push_be = [](std::vector<std::byte>& out, const std::uint32_t value) {
        for (const unsigned shift : {24U, 16U, 8U, 0U})
            out.push_back(static_cast<std::byte>((value >> shift) & 0xffU));
    };
    push_be(zlib, (b << 16U) | a);
    std::vector<std::byte> png;
    for (const std::uint8_t byte : std::array<std::uint8_t, 8>{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'})
        png.push_back(static_cast<std::byte>(byte));
    const auto chunk = [&](const std::string_view type, const std::vector<std::byte>& data) {
        push_be(png, static_cast<std::uint32_t>(data.size()));
        std::vector<std::byte> body;
        for (const char c : type)
            body.push_back(static_cast<std::byte>(c));
        body.insert(body.end(), data.begin(), data.end());
        png.insert(png.end(), body.begin(), body.end());
        push_be(png, Crc32(body));
    };
    std::vector<std::byte> header;
    push_be(header, side);
    push_be(header, side);
    for (const std::uint8_t byte : std::array<std::uint8_t, 5>{8, 6, 0, 0, 0})
        header.push_back(static_cast<std::byte>(byte));
    chunk("IHDR", header);
    chunk("IDAT", zlib);
    chunk("IEND", {});
    return png;
}

std::uint32_t PngSide(const std::vector<std::byte>& png) {
    REQUIRE(png.size() >= 24);
    std::uint32_t value{};
    for (std::size_t i = 16; i < 20; ++i)
        value = (value << 8U) | std::to_integer<std::uint32_t>(png[i]);
    return value;
}

std::vector<std::byte> OnePixelPng() {
    constexpr std::array<std::uint8_t, 68> bytes{
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x04, 0x00, 0x00, 0x00, 0xb5, 0x1c, 0x0c, 0x02, 0x00,
        0x00, 0x00, 0x0b, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x64, 0xf8, 0x0f, 0x00, 0x01, 0x05, 0x01,
        0x01, 0x27, 0x18, 0xe3, 0x66, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    std::vector<std::byte> result;
    result.reserve(bytes.size());
    for (const auto value : bytes)
        result.push_back(static_cast<std::byte>(value));
    return result;
}

class TempDirectory final {
public:
    TempDirectory() {
        path_ = std::filesystem::temp_directory_path() /
                ("ogplay-gui-visuals-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path_);
    }

    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void WriteBytes(const std::filesystem::path& path, const std::span<const std::byte> bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(stream.good());
}

}  // namespace

TEST_CASE("launcher icon resize uses bilinear interpolation") {
    constexpr std::array<std::uint32_t, 4> source{0xffff0000U, 0xff00ff00U, 0xff0000ffU, 0xffffffffU};
    const auto resized = ogplay::app::ResizeArgbBilinear(source, 2, 2, 3, 3);
    REQUIRE(resized.size() == 9);
    CHECK(resized[4] == 0xff808080U);
    CHECK(resized.front() == source.front());
    CHECK(resized.back() == source.back());
    CHECK_THROWS_AS(static_cast<void>(ogplay::app::ResizeArgbBilinear(source, 0, 2, 3, 3)), std::invalid_argument);
}

TEST_CASE("launcher extracts resource label and normalized PNG then caches it") {
    const auto apk = StoredZip({{"AndroidManifest.xml", Manifest(true)},
                                {"resources.arsc", Resources()},
                                {"res/drawable/icon.png", OnePixelPng()}});
    const auto visuals = ogplay::app::ExtractApkApplicationVisuals(apk);
    CHECK(visuals.display_name == "Resource Game");
    CHECK(visuals.fallbacks.empty());
    REQUIRE_FALSE(visuals.icon_png.empty());
    REQUIRE(visuals.icon_png.size() >= 24);
    const auto dimension = [&](std::size_t offset) {
        std::uint32_t value{};
        for (std::size_t i = 0; i < 4; ++i)
            value = (value << 8U) | std::to_integer<std::uint32_t>(visuals.icon_png[offset + i]);
        return value;
    };
    // Never upscaled: the view scales the stored icon once.
    CHECK(dimension(16) == 1);
    CHECK(dimension(20) == 1);

    TempDirectory temporary;
    const auto source = temporary.Path() / "source.apk";
    WriteBytes(source, apk);
    ogplay::app::LibraryStore store(temporary.Path() / "root");
    store.Import({source,
                  {visuals.manifest.package, visuals.display_name, visuals.manifest.version_code, "",
                   "2026-08-13T00:00:00Z", std::nullopt},
                  visuals.icon_png},
                 true);
    CHECK(std::filesystem::file_size(store.EntriesRoot() / visuals.manifest.package / "app/icon.png") ==
          visuals.icon_png.size());
}

TEST_CASE("launcher visual extraction uses literal and explicit fallbacks") {
    const auto literal = StoredZip({{"AndroidManifest.xml", Manifest(true, true)}});
    const auto literal_result = ogplay::app::ExtractApkApplicationVisuals(literal);
    CHECK(literal_result.display_name == "Example Game");
    CHECK(literal_result.Used(ogplay::app::ApplicationVisualFallback::icon_resources_unavailable));
    CHECK_FALSE(literal_result.Used(ogplay::app::ApplicationVisualFallback::label_resources_unavailable));

    const auto empty_label = StoredZip({{"AndroidManifest.xml", Manifest(true, true, 0x7f010000U, 0x7f010001U, "")}});
    const auto empty_result = ogplay::app::ExtractApkApplicationVisuals(empty_label);
    CHECK(empty_result.display_name == "org.example.game");
    CHECK(empty_result.Used(ogplay::app::ApplicationVisualFallback::label_literal_empty));

    const auto controlled_label =
        StoredZip({{"AndroidManifest.xml", Manifest(true, true, 0x7f010000U, 0x7f010001U, "Bad\x01Label")}});
    const auto controlled_result = ogplay::app::ExtractApkApplicationVisuals(controlled_label);
    CHECK(controlled_result.display_name == "org.example.game");
    CHECK(controlled_result.Used(ogplay::app::ApplicationVisualFallback::label_control_characters));

    const auto missing = StoredZip({{"AndroidManifest.xml", Manifest(false)}});
    const auto missing_result = ogplay::app::ExtractApkApplicationVisuals(missing);
    CHECK(missing_result.display_name == "org.example.game");
    CHECK(missing_result.icon_png.empty());
    CHECK(missing_result.Used(ogplay::app::ApplicationVisualFallback::icon_attribute_missing));
    CHECK(missing_result.Used(ogplay::app::ApplicationVisualFallback::label_attribute_missing));
}

TEST_CASE("launcher keeps every translated resource label and stores it in the library") {
    const auto apk = StoredZip(
        {{"AndroidManifest.xml", Manifest(true, false, 0x7f020000U, 0x7f010000U)},
         {"resources.arsc",
          ConfigResources("string", "app_name",
                          {{0, "en", "Sweet Shop"}, {0, "", "糖果铺"}, {0, "zhTW", "糖果舖"}, {0, "ja", ""}})}});
    const auto visuals = ogplay::app::ExtractApkApplicationVisuals(apk);
    CHECK(visuals.display_name == "糖果铺");
    CHECK(visuals.localized_names == std::map<std::string, std::string>{{"en", "Sweet Shop"}, {"zh-TW", "糖果舖"}});

    TempDirectory temporary;
    const auto source = temporary.Path() / "source.apk";
    WriteBytes(source, apk);
    ogplay::app::LibraryStore store(temporary.Path() / "root");
    ogplay::app::LibraryMetadata metadata{visuals.manifest.package,      visuals.display_name,
                                          visuals.manifest.version_code, "",
                                          "2026-11-03T00:00:00Z",        std::nullopt};
    metadata.localized_names = visuals.localized_names;
    store.Import({source, metadata, {}}, true);
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    REQUIRE(entries.front().metadata.has_value());
    const auto& stored = *entries.front().metadata;
    CHECK(stored.localized_names == visuals.localized_names);
    CHECK(ogplay::app::LocalizedDisplayName(stored, "en-US") == "Sweet Shop");
    CHECK(ogplay::app::LocalizedDisplayName(stored, "zh-CN") == "糖果舖");
    CHECK(ogplay::app::LocalizedDisplayName(stored, "ja-JP") == "糖果铺");
}

TEST_CASE("launcher stores resource locales as BCP 47 tags and skips ones a tag cannot carry") {
    // Packed three-letter language "fil" and numeric region "419" (ResourceTypes.cpp packLanguageOrRegion).
    const std::string fil = "\xAD\x05", latin_america = "es\xA4\x24";
    const auto apk = StoredZip({{"AndroidManifest.xml", Manifest(true, false, 0x7f020000U, 0x7f010000U)},
                                {"resources.arsc", ConfigResources("string", "app_name",
                                                                   {{0, "", "Sweet Shop"},
                                                                    {0, "zhTW", "糖果舖"},
                                                                    {0, "zh", "糖果铺", 0, 0, "Hans"},
                                                                    {0, "zhHK", "糖果舖子", 0, 0, "Hant"},
                                                                    {0, fil, "Tindahan"},
                                                                    {0, latin_america, "Tienda"},
                                                                    {0, "in", "Toko"},
                                                                    {0, "iw", "חנות"},
                                                                    {0, "de", "Laden", 0, 0, "", "1996"}})}});
    const auto visuals = ogplay::app::ExtractApkApplicationVisuals(apk);
    CHECK(visuals.display_name == "Sweet Shop");
    CHECK(visuals.localized_names == std::map<std::string, std::string>{{"es-419", "Tienda"},
                                                                        {"fil", "Tindahan"},
                                                                        {"he", "חנות"},
                                                                        {"id", "Toko"},
                                                                        {"zh-Hans", "糖果铺"},
                                                                        {"zh-Hant-HK", "糖果舖子"},
                                                                        {"zh-TW", "糖果舖"}});
}

TEST_CASE("launcher visual extraction rejects damaged APK identity") {
    const std::vector<std::byte> invalid{std::byte{1}, std::byte{2}};
    CHECK_THROWS(static_cast<void>(ogplay::app::ExtractApkApplicationVisuals(invalid)));
}

TEST_CASE("launcher visual extraction records every resource and image fallback") {
    const auto missing_ids = StoredZip(
        {{"AndroidManifest.xml", Manifest(true, false, 0x7f010002U, 0x7f010003U)}, {"resources.arsc", Resources()}});
    const auto missing = ogplay::app::ExtractApkApplicationVisuals(missing_ids);
    CHECK(missing.Used(ogplay::app::ApplicationVisualFallback::icon_resource_missing));
    CHECK(missing.Used(ogplay::app::ApplicationVisualFallback::label_resource_missing));

    const auto unsupported =
        StoredZip({{"AndroidManifest.xml", Manifest(true)}, {"resources.arsc", Resources("res/drawable/icon.xml")}});
    CHECK(ogplay::app::ExtractApkApplicationVisuals(unsupported)
              .Used(ogplay::app::ApplicationVisualFallback::icon_path_unsupported));

    const auto absent_entry = StoredZip({{"AndroidManifest.xml", Manifest(true)}, {"resources.arsc", Resources()}});
    CHECK(ogplay::app::ExtractApkApplicationVisuals(absent_entry)
              .Used(ogplay::app::ApplicationVisualFallback::icon_entry_unavailable));

    const auto bad_image = StoredZip({{"AndroidManifest.xml", Manifest(true)},
                                      {"resources.arsc", Resources()},
                                      {"res/drawable/icon.png", {std::byte{1}, std::byte{2}}}});
    CHECK(ogplay::app::ExtractApkApplicationVisuals(bad_image).Used(
        ogplay::app::ApplicationVisualFallback::icon_decode_failed));
}

TEST_CASE("launcher icon takes the largest PNG density, never upscales and caps the size") {
    const auto apk = StoredZip({{"AndroidManifest.xml", Manifest(true, true)},
                                {"resources.arsc", DensityResources({{0, "res/drawable/icon.png"},
                                                                     {120, "res/drawable-ldpi/icon.png"},
                                                                     {640, "res/drawable-xxxhdpi/icon.png"},
                                                                     {0xfffe, "res/mipmap-anydpi-v26/icon.xml"}})},
                                {"res/drawable/icon.png", SolidPng(48, {255, 0, 0, 255})},
                                {"res/drawable-ldpi/icon.png", SolidPng(36, {0, 255, 0, 255})},
                                {"res/drawable-xxxhdpi/icon.png", SolidPng(192, {0, 0, 255, 255})},
                                {"res/mipmap-anydpi-v26/icon.xml", {std::byte{'<'}}}});
    const auto visuals = ogplay::app::ExtractApkApplicationVisuals(apk);
    CHECK(visuals.fallbacks.empty());
    CHECK(PngSide(visuals.icon_png) == 192);

    const auto large = StoredZip(
        {{"AndroidManifest.xml", Manifest(true, true)},
         {"resources.arsc", DensityResources({{160, "res/drawable-mdpi/icon.png"}, {0, "res/drawable/icon.png"}})},
         {"res/drawable-mdpi/icon.png", SolidPng(48, {255, 0, 0, 255})},
         {"res/drawable/icon.png", SolidPng(512, {0, 0, 255, 255})}});
    CHECK(PngSide(ogplay::app::ExtractApkApplicationVisuals(large).icon_png) == ogplay::app::kLauncherIconMaxSize);

    // A larger density that does not decode yields to the next one instead of a placeholder.
    auto broken = SolidPng(300, {0, 0, 255, 255});
    broken.resize(40);
    const auto fallback =
        StoredZip({{"AndroidManifest.xml", Manifest(true, true)},
                   {"resources.arsc",
                    DensityResources({{240, "res/drawable-hdpi/icon.png"}, {480, "res/drawable-xxhdpi/icon.png"}})},
                   {"res/drawable-hdpi/icon.png", SolidPng(72, {255, 0, 0, 255})},
                   {"res/drawable-xxhdpi/icon.png", broken}});
    const auto recovered = ogplay::app::ExtractApkApplicationVisuals(fallback);
    CHECK(recovered.fallbacks.empty());
    CHECK(PngSide(recovered.icon_png) == 72);
}

TEST_CASE("launcher icon follows a string resource reference and picks the largest drawable PNG") {
    const auto apk = StoredZip(
        {{"AndroidManifest.xml", Manifest(true, true, 0x7f020000U)},
         {"resources.arsc",
          ConfigResources("drawable", "icon",
                          {{0, "", "res/drawable/icon.png"}, {320, "", "res/drawable-xhdpi/icon.png"}}, true)},
         {"res/drawable/icon.png", SolidPng(48, {255, 0, 0, 255})},
         {"res/drawable-xhdpi/icon.png", SolidPng(96, {0, 0, 255, 255})}});
    const auto visuals = ogplay::app::ExtractApkApplicationVisuals(apk);
    CHECK(visuals.fallbacks.empty());
    CHECK(PngSide(visuals.icon_png) == 96);
}

TEST_CASE("launcher icon follows a string alias to qualified drawable variants") {
    std::vector<ResourceConfig> configs{{160, "", "res/drawable-mdpi-v4/icon.png", 4},
                                        {320, "", "res/drawable-xhdpi-v4/icon.png", 4}};
    SUBCASE("all drawable variants require API 4") {}
    SUBCASE("a larger drawable requiring API 20 is skipped") {
        configs.push_back({480, "", "res/drawable-xxhdpi-v20/icon.png", 20});
    }
    SUBCASE("the drawable has only a landscape variant") {
        configs = {{320, "", "res/drawable-land-xhdpi-v4/icon.png", 4, 2}};
    }

    const auto apk = StoredZip({{"AndroidManifest.xml", Manifest(true, true, 0x7f020000U)},
                                {"resources.arsc", ConfigResources("drawable", "icon", configs, true)},
                                {"res/drawable-mdpi-v4/icon.png", SolidPng(48, {255, 0, 0, 255})},
                                {"res/drawable-xhdpi-v4/icon.png", SolidPng(96, {0, 0, 255, 255})},
                                {"res/drawable-xxhdpi-v20/icon.png", SolidPng(144, {0, 255, 0, 255})},
                                {"res/drawable-land-xhdpi-v4/icon.png", SolidPng(96, {0, 0, 255, 255})}});
    const auto visuals = ogplay::app::ExtractApkApplicationVisuals(apk);
    CHECK(visuals.fallbacks.empty());
    REQUIRE_FALSE(visuals.icon_png.empty());
    CHECK(PngSide(visuals.icon_png) == 96);
}

TEST_CASE("library refresh re-extracts stored icons with the current rule") {
    TempDirectory temporary;
    const auto source = temporary.Path() / "source.apk";
    WriteBytes(source, StoredZip({{"AndroidManifest.xml", Manifest(true, true)},
                                  {"resources.arsc", DensityResources({{120, "res/drawable-ldpi/icon.png"},
                                                                       {320, "res/drawable-xhdpi/icon.png"}})},
                                  {"res/drawable-ldpi/icon.png", SolidPng(36, {255, 0, 0, 255})},
                                  {"res/drawable-xhdpi/icon.png", SolidPng(96, {0, 0, 255, 255})}}));
    ogplay::app::LibraryStore store(temporary.Path() / "root");
    const auto stale = SolidPng(128, {0, 255, 0, 255});
    const auto id = store.Import(
        {source, {"org.example.game", "Example Game", 1, "", "2026-10-24T00:00:00Z", std::nullopt}, stale}, true);
    CHECK(store.RefreshIcons() == std::vector<std::string>{id});
    const auto entries = store.LoadEntries();
    REQUIRE(entries.size() == 1);
    CHECK(PngSide(entries.front().icon_png) == 96);
    CHECK(store.RefreshIcons().empty());
}

namespace {

// A test icon: `fill` inside a rounded square of corner `radius` (share of the side) inset by `margin`
// pixels of soft half-transparent shadow, transparent elsewhere.
std::vector<std::byte> RoundedIconPng(const std::uint32_t side, const std::array<std::uint8_t, 3> fill,
                                      const float radius, const std::uint32_t margin) {
    ogplay::app::RgbaImage image{side, side, std::vector<std::uint8_t>(static_cast<std::size_t>(side) * side * 4U)};
    const float r = radius * static_cast<float>(side - 2 * margin), lo = static_cast<float>(margin),
                hi = static_cast<float>(side - margin);
    for (std::uint32_t y = 0; y < side; ++y)
        for (std::uint32_t x = 0; x < side; ++x) {
            const float px = static_cast<float>(x) + 0.5F, py = static_cast<float>(y) + 0.5F;
            const float cx = std::clamp(px, lo + r, hi - r), cy = std::clamp(py, lo + r, hi - r);
            const bool body =
                px >= lo && px < hi && py >= lo && py < hi && (px - cx) * (px - cx) + (py - cy) * (py - cy) <= r * r;
            auto* p = &image.pixels[(static_cast<std::size_t>(y) * side + x) * 4U];
            if (body) {
                p[0] = fill[0];
                p[1] = fill[1];
                p[2] = fill[2];
                p[3] = 255;
            } else if (margin && px >= lo - margin && px < hi + margin && py >= lo - margin && py < hi + margin)
                p[3] = 90;
        }
    return ogplay::app::EncodeRgbaPng(image);
}

std::vector<std::byte> ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file);
    std::vector<std::byte> bytes;
    for (char c; file.get(c);)
        bytes.push_back(static_cast<std::byte>(c));
    return bytes;
}

const std::uint8_t* Pixel(const ogplay::app::RgbaImage& image, const std::uint32_t x, const std::uint32_t y) {
    return &image.pixels[(static_cast<std::size_t>(y) * image.width + x) * 4U];
}

}  // namespace

TEST_CASE("running icon composes the game icon with the OGPlay badge or base") {
    using ogplay::app::RunningIconStyle;
    const auto cartridge = ReadFile(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/branding/ogplay-cartridge.png");
    const auto red = RoundedIconPng(96, {230, 20, 20}, 0.0F, 0);
    constexpr std::uint32_t kSide = 256;

    const auto badge = ogplay::app::ComposeRunningIcon(red, cartridge, RunningIconStyle::badge, kSide);
    REQUIRE(badge.width == kSide);
    REQUIRE(badge.pixels.size() == kSide * kSide * 4U);
    CHECK(Pixel(badge, 2, 2)[3] == 0);       // outside the rounded plate
    CHECK(Pixel(badge, 100, 100)[0] > 200);  // the game fills the plate, no backing
    CHECK(Pixel(badge, 100, 100)[3] == 255);
#if defined(_WIN32)
    // Match the enlarged application ICO: about 91% solid body, plus the full corner badge.
    CHECK(Pixel(badge, 12, 128)[3] == 255);
    CHECK(Pixel(badge, 243, 128)[3] == 255);
#else
    CHECK(Pixel(badge, 17, 128)[3] < 128);
    CHECK(Pixel(badge, 238, 128)[3] < 128);
#endif
    const auto white = [&](const ogplay::app::RgbaImage& image) {
        int count = 0;
        for (std::uint32_t y = kSide / 2; y < kSide; ++y)
            for (std::uint32_t x = kSide / 2; x < kSide; ++x)
                count += Pixel(image, x, y)[0] > 240 && Pixel(image, x, y)[1] > 240 && Pixel(image, x, y)[2] > 240 &&
                         Pixel(image, x, y)[3] > 240;
        return count;
    };
    CHECK(white(badge) > 500);  // the round white badge, bottom-right
#if defined(_WIN32)
    // The larger plate must not crop the circular badge at the right or bottom canvas edge.
    CHECK(Pixel(badge, 255, 200)[3] < 128);
    CHECK(Pixel(badge, 200, 255)[3] < 128);
#endif

    const auto cradle = ogplay::app::ComposeRunningIcon(red, cartridge, RunningIconStyle::cradle, kSide);
    CHECK(white(cradle) < 100);
    CHECK(Pixel(cradle, kSide / 2, kSide * 35 / 100)[0] > 200);  // the card is the game icon
    int blue = 0;
    for (std::uint32_t x = kSide / 4; x < kSide * 3 / 4; ++x) {
        const auto* p = Pixel(cradle, x, kSide * 85 / 100);
        blue += p[2] > 150 && p[0] < 120 && p[3] == 255;
    }
    CHECK(blue > static_cast<int>(kSide / 2) * 9 / 10);  // the OGPlay blue base holds it
#if defined(_WIN32)
    CHECK(Pixel(cradle, 38, 100)[0] > 200);  // the game card also uses the expanded Windows grid
    CHECK(Pixel(cradle, 38, 100)[3] == 255);
#endif

    CHECK(ogplay::app::ParseRunningIconStyle("badge") == RunningIconStyle::badge);
    CHECK_FALSE(ogplay::app::ParseRunningIconStyle("plain").has_value());
    CHECK_THROWS_AS(static_cast<void>(ogplay::app::ComposeRunningIcon(red, cartridge, RunningIconStyle::badge, 8)),
                    std::invalid_argument);
    const std::array<std::byte, 4> broken{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::app::ComposeRunningIcon(broken, cartridge, RunningIconStyle::cradle, kSide)),
        std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(ogplay::app::ComposeRunningIcon(RoundedIconPng(32, {0, 0, 0}, 0.0F, 16),
                                                                      cartridge, RunningIconStyle::cradle, kSide)),
                    std::invalid_argument);
}

TEST_CASE("running icon crops rounded icons and soft shadows instead of backing them") {
    const auto cartridge = ReadFile(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/branding/ogplay-cartridge.png");
    // Rounder than the macOS corner, inside a soft shadow margin: no transparent pixel may remain in the plate.
    const auto rounded = RoundedIconPng(120, {20, 160, 90}, 0.32F, 6);
    const auto icon = ogplay::app::ComposeRunningIcon(rounded, cartridge, ogplay::app::RunningIconStyle::badge, 256);
    const float inset = 256.0F * 100.0F / 1024.0F, body = 256.0F - 2.0F * inset, radius = body * 185.0F / 824.0F - 1.5F;
    int holes = 0;
    for (std::uint32_t y = 0; y < 128; ++y)  // the top-left quarter: clear of the badge
        for (std::uint32_t x = 0; x < 128; ++x) {
            const float px = static_cast<float>(x) + 0.5F, py = static_cast<float>(y) + 0.5F;
            const float lo = inset + 1.5F;
            if (px < lo || py < lo) continue;
            const float cx = std::max(px, lo + radius), cy = std::max(py, lo + radius);
            if ((px - cx) * (px - cx) + (py - cy) * (py - cy) > radius * radius) continue;
            holes += Pixel(icon, x, y)[3] < 250;
        }
    CHECK(holes == 0);
    CHECK(Pixel(icon, 128, 60)[1] > 120);  // green, not a white backing plate
}

TEST_CASE("running icon composes every requested size from one crop") {
    const auto cartridge = ReadFile(std::filesystem::path(OGPLAY_SOURCE_DIR) / "data/branding/ogplay-cartridge.png");
    const auto green = RoundedIconPng(96, {20, 160, 90}, 0.0F, 0);
    const std::uint32_t sizes[]{64, 16};
    const auto icons = ogplay::app::ComposeRunningIcons(green, cartridge, ogplay::app::RunningIconStyle::badge, sizes);
    REQUIRE(icons.size() == 2);
    CHECK(icons[0].width == 64);
    CHECK(icons[1].width == 16);
    CHECK(icons[1].pixels.size() == 16U * 16U * 4U);
    CHECK(Pixel(icons[1], 5, 5)[1] > 120);  // still the game icon at the smallest Windows metric
    CHECK(Pixel(icons[1], 5, 5)[3] == 255);
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::app::ComposeRunningIcons(green, cartridge, ogplay::app::RunningIconStyle::badge, {})),
        std::invalid_argument);
}
