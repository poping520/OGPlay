#include "ogplay/app/library.h"
#include "external_data.h"
#include "game_data.h"
#include "locks.h"
#include "screen_settings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cctype>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <system_error>
#include <utility>

#include "ogplay/app/diagnostic_report.h"
#include "ogplay/base/text.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::app {
namespace {

constexpr std::uint32_t kSchema = 1;
// instance.toml keeps label translations as a table: localized_names.<BCP 47 tag> = "...".
constexpr std::string_view kLocalizedPrefix = "localized_names.";

[[nodiscard]] bool SafeEntryKey(const std::string_view key) {
    if (key.empty() || key == "." || key == ".." || key.find('/') != std::string_view::npos ||
        key.find('\\') != std::string_view::npos || key.find(':') != std::string_view::npos ||
        key.find('\0') != std::string_view::npos) {
        return false;
    }
    return true;
}

[[nodiscard]] bool ImportTemporaryKey(const std::string_view key) {
    return key.size() > std::string_view("..importing").size() && key.front() == '.' && key.ends_with(".importing");
}

[[nodiscard]] std::string EscapeToml(const std::string_view text) {
    std::string result;
    result.reserve(text.size() + 2);
    result.push_back('"');
    for (const char character : text) {
        switch (character) {
        case '\\': result.append("\\\\"); break;
        case '"': result.append("\\\""); break;
        case '\n': result.append("\\n"); break;
        case '\r': result.append("\\r"); break;
        case '\t': result.append("\\t"); break;
        default:
            if (static_cast<unsigned char>(character) < 0x20U) {
                throw LibraryError(LibraryErrorCode::invalid_argument, "TOML string contains a control character");
            }
            result.push_back(character);
            break;
        }
    }
    result.push_back('"');
    return result;
}

[[nodiscard]] std::string ParseTomlString(const std::string_view value) {
    if (value.size() < 2 || value.front() != '"' || value.back() != '"') {
        throw std::runtime_error("value is not a TOML basic string");
    }
    std::string result;
    for (std::size_t index = 1; index + 1 < value.size(); ++index) {
        const char character = value[index];
        if (character != '\\') {
            if (static_cast<unsigned char>(character) < 0x20U) {
                throw std::runtime_error("TOML string contains a control character");
            }
            if (character == '"') throw std::runtime_error("TOML string has an unescaped quote");
            result.push_back(character);
            continue;
        }
        if (++index + 1 >= value.size()) throw std::runtime_error("truncated TOML escape");
        switch (value[index]) {
        case '\\': result.push_back('\\'); break;
        case '"': result.push_back('"'); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        default: throw std::runtime_error("unsupported TOML escape");
        }
    }
    if (!base::IsValidUtf8(result)) {
        throw std::runtime_error("TOML string is not valid UTF-8");
    }
    return result;
}

using FlatToml = std::map<std::string, std::string, std::less<>>;

[[nodiscard]] FlatToml ParseFlatToml(const std::string_view text) {
    if (!base::IsValidUtf8(text)) {
        throw std::runtime_error("TOML document is not valid UTF-8");
    }
    FlatToml values;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        const auto end = text.find('\n', begin);
        auto line = std::string(base::TrimAsciiWhitespace(
            text.substr(begin, end == std::string_view::npos ? text.size() - begin : end - begin)));
        if (!line.empty()) {
            const auto equals = line.find('=');
            if (equals == std::string::npos) {
                throw std::runtime_error("TOML line must contain one assignment");
            }
            auto key = std::string(base::TrimAsciiWhitespace(std::string_view(line).substr(0, equals)));
            auto value = std::string(base::TrimAsciiWhitespace(std::string_view(line).substr(equals + 1)));
            if (key.empty() || value.empty() || !values.emplace(key, value).second) {
                throw std::runtime_error("TOML contains an empty or duplicate key");
            }
        }
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    // Stay standard TOML: a dotted key makes each prefix a table, so no prefix may also hold a value.
    for (const auto& [key, value] : values)
        for (auto dot = key.find('.'); dot != std::string::npos; dot = key.find('.', dot + 1))
            if (values.contains(std::string_view(key).substr(0, dot)))
                throw std::runtime_error("TOML key is both a value and a table");
    return values;
}

[[nodiscard]] std::string ReadText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open file");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::vector<std::byte> ReadIcon(const std::filesystem::path& path) {
    constexpr std::uintmax_t maximum_icon_bytes = 4U * 1024U * 1024U;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > maximum_icon_bytes) return {};
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!input) return {};
    return bytes;
}

void WriteText(const std::filesystem::path& path, const std::string_view text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot create file");
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!output) throw std::runtime_error("cannot write complete file");
}

[[nodiscard]] std::string PathUtf8(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] std::filesystem::path Utf8Path(const std::string_view text) {
    const auto* begin = reinterpret_cast<const char8_t*>(text.data());
    return std::filesystem::path(std::u8string(begin, begin + text.size()));
}

[[nodiscard]] std::uint32_t ParseUint32(const std::string_view value, const std::string_view field) {
    std::uint32_t result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
        throw std::runtime_error(std::string(field) + " is not an unsigned integer");
    }
    return result;
}

[[nodiscard]] const std::string& Require(const FlatToml& values, const std::string_view key) {
    const auto item = values.find(key);
    if (item == values.end()) throw std::runtime_error(std::string(key) + " is missing");
    return item->second;
}

// The reserved ANGLE preferences never affected launches. Keep the default or inherit.
bool IsLegacyBackend(std::string_view key, const std::string& value) {
    return key == "angle_backend" && (value == "hardware-only" || value == "software-only");
}

// Loaders skip keys they do not know instead of rejecting the whole file.
[[nodiscard]] const SettingDefinition* KnownSetting(const std::vector<SettingDefinition>& fields,
                                                    const std::string_view key) {
    const auto found = std::find_if(fields.begin(), fields.end(), [&](const auto& field) { return field.key == key; });
    return found == fields.end() ? nullptr : &*found;
}

constexpr std::string_view kInstanceFile = "instance.toml";

[[nodiscard]] std::string FoldName(std::string_view text) {
    std::string folded(text);
    for (auto& character : folded)
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    return folded;
}

// Gives every name below directory the host spelling storage uses for it (SandboxStore::EscapeSegment).
void EscapeTree(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> children;
    for (const auto& child : std::filesystem::directory_iterator(directory))
        children.push_back(child.path());
    for (auto child : children) {
        const auto escaped = Utf8Path(runtime::SandboxStore::EscapeSegment(PathUtf8(child.filename())));
        if (escaped != child.filename()) {
            std::filesystem::rename(child, directory / escaped);
            child = directory / escaped;
        }
        if (std::filesystem::is_directory(child) && !std::filesystem::is_symlink(child)) EscapeTree(child);
    }
}

// Moves every file of source into target, replacing files of the same path and
// keeping everything else target already holds; source is gone afterwards.
// Names in source must already be storage host names (EscapeTree).
void MergeDirectory(const std::filesystem::path& source, const std::filesystem::path& target) {
    std::error_code error;
    if (!std::filesystem::exists(target, error)) {
        std::filesystem::create_directories(target.parent_path());
        std::filesystem::rename(source, target);
        return;
    }
    if (!std::filesystem::is_directory(target))
        throw std::runtime_error("data pack target is a file: " + target.string());
    std::vector<std::filesystem::path> children;
    for (const auto& child : std::filesystem::directory_iterator(source))
        children.push_back(child.path());
    for (const auto& child : children) {
        // Same rule as the guest: an existing name that differs only in ASCII case is the same entry.
        auto destination = target / child.filename();
        for (const auto& existing : std::filesystem::directory_iterator(target))
            if (FoldName(existing.path().filename().string()) == FoldName(child.filename().string()))
                destination = existing.path();
        if (std::filesystem::is_directory(child) && std::filesystem::is_directory(destination)) {
            MergeDirectory(child, destination);
            continue;
        }
        if (std::filesystem::exists(destination)) std::filesystem::remove_all(destination);
        std::filesystem::rename(child, destination);
    }
    std::filesystem::remove(source);
}

}  // namespace

std::filesystem::path LibraryApkPath(const std::filesystem::path& entry_directory) {
    return entry_directory / "app" / "base.apk";
}

std::filesystem::path LibraryIconPath(const std::filesystem::path& entry_directory) {
    return entry_directory / "app" / "icon.png";
}

std::filesystem::path LibraryStoragePath(const std::filesystem::path& entry_directory) {
    return entry_directory / "storage";
}

std::filesystem::path LibraryRunPath(const std::filesystem::path& entry_directory) {
    return entry_directory / "run";
}

std::filesystem::path LibraryPlayPath(const std::filesystem::path& entry_directory) {
    return entry_directory / "play";
}

std::filesystem::path LibraryStorageDirectory(const std::filesystem::path& entry_directory,
                                              const std::string_view guest_dir) {
    ValidateExternalGuestDirectory(guest_dir);
    auto host = LibraryStoragePath(entry_directory) / "sdcard";
    auto rest = guest_dir.substr(std::string_view("/sdcard").size());
    while (!rest.empty()) {
        rest.remove_prefix(1);
        const auto slash = rest.find('/');
        const auto segment = rest.substr(0, slash);
        rest = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
        auto name = runtime::SandboxStore::EscapeSegment(segment);
        std::error_code error;
        if (std::filesystem::is_directory(host, error)) {
            for (std::filesystem::directory_iterator it(host, error), end; !error && it != end; it.increment(error))
                if (FoldName(PathUtf8(it->path().filename())) == FoldName(name)) {
                    name = PathUtf8(it->path().filename());
                    break;
                }
        }
        host /= Utf8Path(name);
    }
    return host;
}

bool IsLibraryLocaleTag(const std::string_view tag) {
    const auto all = [](std::string_view text, auto predicate) {
        return std::all_of(text.begin(), text.end(), predicate);
    };
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    auto rest = tag;
    const auto next = [&rest] {
        const auto dash = rest.find('-');
        const auto part = rest.substr(0, dash);
        rest = dash == std::string_view::npos ? std::string_view{} : rest.substr(dash + 1);
        return part;
    };
    const auto ends_with_dash = !tag.empty() && tag.back() == '-';
    if (const auto language = next(); language.size() < 2 || language.size() > 3 || !all(language, lower)) return false;
    auto part = next();
    if (part.size() == 4 && upper(part[0]) && all(part.substr(1), lower)) part = next();
    if (!part.empty() && !((part.size() == 2 && all(part, upper)) || (part.size() == 3 && all(part, digit))))
        return false;
    return rest.empty() && !ends_with_dash;
}

std::string LocalizedDisplayName(const LibraryMetadata& metadata, const std::string_view language) {
    const auto& names = metadata.localized_names;
    if (const auto exact = names.find(std::string(language)); exact != names.end()) return exact->second;
    const auto base = std::string(language.substr(0, language.find('-')));
    if (const auto plain = names.find(base); plain != names.end()) return plain->second;
    // Another region of the same language still reads better than the default.
    if (const auto variant = names.lower_bound(base + "-");
        variant != names.end() && variant->first.starts_with(base + "-"))
        return variant->second;
    return metadata.display_name;
}

namespace {

void ValidateMetadata(const LibraryMetadata& metadata) {
    if (!base::IsValidPackageName(metadata.package)) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library package name is invalid");
    }
    if (metadata.display_name.empty() || !base::IsValidUtf8(metadata.display_name) ||
        !base::IsValidUtf8(metadata.version_name) || metadata.imported_at.empty() ||
        !base::IsValidUtf8(metadata.imported_at)) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library metadata is incomplete or invalid");
    }
    for (const auto& [locale, name] : metadata.localized_names) {
        if (!IsLibraryLocaleTag(locale) || name.empty() || !base::IsValidUtf8(name))
            throw LibraryError(LibraryErrorCode::invalid_argument, "library localized name is invalid");
    }
    if (metadata.profile_id.has_value() && (metadata.profile_id->empty() || !base::IsValidUtf8(*metadata.profile_id))) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library profile id is invalid");
    }
    if (metadata.data_dir.has_value()) ValidateExternalGuestDirectory(*metadata.data_dir);
    for (const auto& [key, value] : metadata.unknown_values) {
        const auto bare = !key.empty() && std::ranges::all_of(key, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                   c == '.';
        });
        if (!bare || value.empty() || value.find_first_of("\r\n") != std::string::npos || !base::IsValidUtf8(value))
            throw LibraryError(LibraryErrorCode::invalid_argument, "library metadata kept key is invalid");
    }
}

[[nodiscard]] std::string EncodeMetadata(const LibraryMetadata& metadata) {
    ValidateMetadata(metadata);
    std::string text = "schema = 1\npackage = " + EscapeToml(metadata.package) +
                       "\ndisplay_name = " + EscapeToml(metadata.display_name) +
                       "\nversion_code = " + std::to_string(metadata.version_code) +
                       "\nversion_name = " + EscapeToml(metadata.version_name) +
                       "\nimported_at = " + EscapeToml(metadata.imported_at) + "\n";
    for (const auto& [locale, name] : metadata.localized_names)
        text.append(kLocalizedPrefix).append(locale).append(" = ").append(EscapeToml(name)).push_back('\n');
    if (metadata.profile_id.has_value()) {
        text.append("profile_id = ").append(EscapeToml(*metadata.profile_id)).push_back('\n');
    }
    if (metadata.data_dir.has_value())
        text.append("data_dir = ").append(EscapeToml(*metadata.data_dir)).push_back('\n');
    for (const auto& [key, value] : metadata.unknown_values)
        text.append(key).append(" = ").append(value).push_back('\n');
    // Kept keys come from a file that already parsed; parsing the result still rejects a clash with a known key.
    try {
        static_cast<void>(ParseFlatToml(text));
    } catch (const std::exception& error) {
        throw LibraryError(LibraryErrorCode::invalid_argument, std::string("library metadata: ") + error.what());
    }
    return text;
}

[[nodiscard]] LibraryMetadata DecodeMetadata(const std::string_view text) {
    const auto values = ParseFlatToml(text);
    if (ParseUint32(Require(values, "schema"), "schema") != kSchema) {
        throw std::runtime_error("library metadata schema is not supported");
    }
    LibraryMetadata metadata;
    metadata.package = ParseTomlString(Require(values, "package"));
    metadata.display_name = ParseTomlString(Require(values, "display_name"));
    for (auto item = values.lower_bound(kLocalizedPrefix);
         item != values.end() && item->first.starts_with(kLocalizedPrefix); ++item)
        metadata.localized_names.emplace(item->first.substr(kLocalizedPrefix.size()), ParseTomlString(item->second));
    metadata.version_code = ParseUint32(Require(values, "version_code"), "version_code");
    metadata.version_name = ParseTomlString(Require(values, "version_name"));
    metadata.imported_at = ParseTomlString(Require(values, "imported_at"));
    if (const auto item = values.find("profile_id"); item != values.end()) {
        metadata.profile_id = ParseTomlString(item->second);
    }
    if (const auto item = values.find("data_dir"); item != values.end())
        metadata.data_dir = ParseTomlString(item->second);
    // Keys a later OGPlay may add are skipped, and kept as written so an in-place rewrite does not drop them.
    constexpr std::array<std::string_view, 8> kKnown{"schema",       "package",     "display_name", "version_code",
                                                     "version_name", "imported_at", "profile_id",   "data_dir"};
    for (const auto& [key, value] : values)
        if (!key.starts_with(kLocalizedPrefix) && std::ranges::find(kKnown, key) == kKnown.end())
            metadata.unknown_values.emplace(key, value);
    ValidateMetadata(metadata);
    return metadata;
}

[[nodiscard]] std::string EncodeConfig(const LibraryConfig& config) {
    ValidateLibraryConfigValues(config);
    std::string text = "schema = 2\n";
    if (config.profiles_dir) text += "profiles_dir = " + EscapeToml(PathUtf8(*config.profiles_dir)) + "\n";
    for (const auto& [key, value] : config.values) {
        text += key + " = ";
        if (const auto flag = std::get_if<bool>(&value))
            text += *flag ? "true" : "false";
        else if (const auto number = std::get_if<std::uint32_t>(&value))
            text += std::to_string(*number);
        else
            text += EscapeToml(std::get<std::string>(value));
        text += "\n";
    }
    return text;
}

[[nodiscard]] LibraryConfig DecodeConfig(const std::string_view text) {
    const auto values = ParseFlatToml(text);
    if (ParseUint32(Require(values, "schema"), "schema") != 2)
        throw std::runtime_error("library config schema is not supported");
    LibraryConfig config;
    for (const auto& [key, value] : values) {
        const auto* field = KnownSetting(SettingDefinitions(), key);
        if (field == nullptr) continue;
        if (std::holds_alternative<bool>(field->initial)) {
            if (value != "true" && value != "false") throw std::runtime_error(key + " requires a boolean");
            SetSetting(config, key, value == "true");
        } else if (std::holds_alternative<std::uint32_t>(field->initial))
            SetSetting(config, key, ParseUint32(value, key));
        else {
            auto text = ParseTomlString(value);
            if (IsLegacyBackend(key, text)) continue;
            // The former reserved device_preset row stored an empty string.
            if (key == "device_preset" && text.empty()) continue;
            SetSetting(config, key, std::move(text));
        }
    }
    MigrateLegacyScreenDefaults(config.values, true);
    MigrateLegacyScreenSize(config.values, true);
    return config;
}

// 1 for the bare package, N for package-N (N >= 2); other names are not ids.
[[nodiscard]] std::optional<std::uint32_t> InstallationNumber(const std::string_view name,
                                                              const std::string_view package) {
    if (name == package) return 1U;
    if (!name.starts_with(package) || name.size() <= package.size() + 1U || name[package.size()] != '-')
        return std::nullopt;
    std::uint32_t number{};
    const auto suffix = name.substr(package.size() + 1U);
    const auto parsed = std::from_chars(suffix.data(), suffix.data() + suffix.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != suffix.data() + suffix.size() || number < 2U || suffix.front() == '0')
        return std::nullopt;
    return number;
}

void RemoveTree(const std::filesystem::path& path) {
    std::error_code error;
    static_cast<void>(std::filesystem::remove_all(path, error));
    if (error) throw std::filesystem::filesystem_error("remove_all", path, error);
}

}  // namespace

LibraryError::LibraryError(const LibraryErrorCode code, std::string message, std::filesystem::path path)
    : std::runtime_error(std::move(message)), code_(code), path_(std::move(path)) {}

LibraryError::LibraryError(const LibraryErrorCode code, std::string message, UiMessage ui, std::filesystem::path path)
    : std::runtime_error(std::move(message)), code_(code), path_(std::move(path)), ui_(std::move(ui)) {}

const UiMessage& LibraryError::Message() const noexcept {
    return ui_;
}

LibraryErrorCode LibraryError::Code() const noexcept {
    return code_;
}

const std::filesystem::path& LibraryError::Path() const noexcept {
    return path_;
}

namespace {
template <class Config, class Decode>
Config LoadConfigFile(const std::filesystem::path& path, Decode decode) {
    auto source = path;
    std::error_code error;
    if (!std::filesystem::exists(path, error)) {
        if (error) {
            throw LibraryError(LibraryErrorCode::io_error, "cannot inspect library config", path);
        }
        // Readers share the lock, so an interrupted save's backup is read without
        // republishing it; the next exclusive save writes the primary file again.
        source += ".bak";
        if (!std::filesystem::exists(source, error)) {
            if (error) {
                throw LibraryError(LibraryErrorCode::io_error, "cannot inspect library config backup", source);
            }
            return {};
        }
    }
    try {
        return decode(ReadText(source));
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::corrupt_config,
                           std::string("library config is damaged: ") + exception.what(), source);
    }
}

}  // namespace

LibraryConfig LoadLibraryConfig(const std::filesystem::path& root) {
    auto lock = RequireLibraryReadLock(root);
    return LoadConfigFile<LibraryConfig>(root / "config.toml", DecodeConfig);
}

static GameSettings LoadGameSettingsUnlocked(const std::filesystem::path& directory) {
    return LoadConfigFile<GameSettings>(directory / "settings.toml", [](std::string_view text) {
        const auto values = ParseFlatToml(text);
        if (ParseUint32(Require(values, "schema"), "schema") != 1)
            throw std::invalid_argument("unsupported instance settings schema");
        GameSettings settings;
        for (const auto& [key, value] : values) {
            const auto* field = KnownSetting(GameSettingDefinitions(), key);
            if (field == nullptr) continue;
            SettingValue parsed;
            if (std::holds_alternative<bool>(field->initial)) {
                if (value != "true" && value != "false") throw std::invalid_argument("invalid boolean: " + key);
                parsed = value == "true";
            } else if (std::holds_alternative<std::uint32_t>(field->initial))
                parsed = ParseUint32(value, key);
            else {
                auto text = ParseTomlString(value);
                if (IsLegacyBackend(key, text)) continue;
                parsed = std::move(text);
            }
            // The former reserved locale/device_preset rows used an empty string for no override.
            if ((key == "locale" || key == "device_preset") && parsed == SettingValue{std::string()}) continue;
            ValidateSettingValue(*field, parsed);
            settings.values[key] = std::move(parsed);
        }
        MigrateLegacyScreenDefaults(settings.values, false);
        MigrateLegacyScreenSize(settings.values, false);
        return settings;
    });
}

void ValidateLibraryConfigDirectories(const LibraryConfig& config) {
    const auto require_directory = [](const std::filesystem::path& path, const std::string_view name) {
        std::error_code error;
        if (path.empty() || !std::filesystem::is_directory(path, error) || error) {
            throw LibraryError(LibraryErrorCode::not_found, std::string(name) + " is unavailable", path);
        }
    };
    ValidateLibraryConfigValues(config);
    for (const auto& field : SettingDefinitions()) {
        if (!field.directory) continue;
        const auto text = std::get<std::string>(Setting(config, field.key));
        if (!text.empty()) require_directory(Utf8Path(text), field.label);
    }
}

namespace {
void SaveConfigFile(const std::filesystem::path& target, const std::string& text) {
    try {
        std::filesystem::create_directories(target.parent_path());
        auto temporary = target;
        temporary += ".tmp";
        auto backup = target;
        backup += ".bak";
        WriteText(temporary, text);
        std::error_code error;
        const auto had_target = std::filesystem::exists(target, error);
        if (error) {
            throw std::filesystem::filesystem_error("exists", target, error);
        }
        // Without a primary file the backup is the last good copy readers use.
        if (had_target) {
            static_cast<void>(std::filesystem::remove(backup, error));
            if (error) {
                throw std::filesystem::filesystem_error("remove", backup, error);
            }
            std::filesystem::rename(target, backup, error);
            if (error) {
                throw std::filesystem::filesystem_error("rename", target, backup, error);
            }
        }
        std::filesystem::rename(temporary, target, error);
        if (error) {
            static_cast<void>(std::filesystem::remove(temporary));
            if (had_target) {
                std::error_code restore_error;
                std::filesystem::rename(backup, target, restore_error);
            }
            throw std::filesystem::filesystem_error("rename", temporary, target, error);
        }
        static_cast<void>(std::filesystem::remove(backup, error));
    } catch (const LibraryError&) {
        throw;
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot save library config: ") + exception.what(),
                           target);
    }
}
}  // namespace

void SaveLibraryConfig(const std::filesystem::path& root, const LibraryConfig& config) {
    auto lock = RequireLibraryLock(root);
    SaveConfigFile(root / "config.toml", EncodeConfig(config));
}

static void SaveGameSettingsUnlocked(const std::filesystem::path& directory, const GameSettings& settings) {
    ValidateGameSettings(settings);
    if (!std::filesystem::is_directory(directory)) throw std::invalid_argument("instance directory unavailable");
    std::string text = "schema = 1\n";
    for (const auto& [key, value] : settings.values) {
        text += key + " = ";
        if (const auto flag = std::get_if<bool>(&value))
            text += *flag ? "true" : "false";
        else if (const auto number = std::get_if<std::uint32_t>(&value))
            text += std::to_string(*number);
        else
            text += EscapeToml(std::get<std::string>(value));
        text += "\n";
    }
    SaveConfigFile(directory / "settings.toml", text);
}

GameSettings LoadGameSettings(const std::filesystem::path& directory) {
    std::optional<hal::FileLock> lock;
    if (directory.parent_path().filename() == "library")
        lock.emplace(RequireLibraryReadLock(directory.parent_path().parent_path()));
    return LoadGameSettingsUnlocked(directory);
}

void SaveGameSettings(const std::filesystem::path& directory, const GameSettings& settings) {
    std::optional<hal::FileLock> lock;
    if (directory.parent_path().filename() == "library")
        lock.emplace(RequireLibraryLock(directory.parent_path().parent_path()));
    SaveGameSettingsUnlocked(directory, settings);
}

namespace {
// Moves the copied pack's files to guest in storage and records the new place. Callers hold the library lock.
void MoveDataPack(const LibraryStore& store, const LibraryEntry& entry, const std::string& guest) {
    auto metadata = *entry.metadata;
    if (FoldName(*metadata.data_dir) == FoldName(guest)) return;
    const auto running = TryRunningLock(store, entry.key);
    if (!running)
        throw LibraryError(LibraryErrorCode::running,
                           "instance_running: game is running; stop it before moving its data pack",
                           UiMessage{"host.error.gameRunning"}, entry.directory);
    const auto source = LibraryStorageDirectory(entry.directory, *metadata.data_dir);
    const auto destination = LibraryStorageDirectory(entry.directory, guest);
    try {
        if (std::filesystem::exists(source)) {
            // Through run/ first: the new place may lie inside or above the old one.
            const auto staging = LibraryRunPath(entry.directory) / "data-move";
            std::filesystem::create_directories(staging.parent_path());
            std::filesystem::remove_all(staging);
            std::filesystem::rename(source, staging);
            try {
                MergeDirectory(staging, destination);
            } catch (...) {
                std::error_code restore;
                if (std::filesystem::exists(staging, restore)) {
                    std::filesystem::create_directories(source.parent_path(), restore);
                    std::filesystem::rename(staging, source, restore);
                }
                throw;
            }
        }
        metadata.data_dir = guest;
        SaveConfigFile(entry.directory / kInstanceFile, EncodeMetadata(metadata));
    } catch (const LibraryError&) {
        throw;
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot move data pack: ") + exception.what(),
                           destination);
    }
}
}  // namespace

GameSettings PatchGameSettings(const LibraryStore& store, std::string_view id, const GameSettings& changes,
                               std::span<const std::string> unset) {
    ValidateGameSettings(changes, true);
    for (const auto& key : unset)
        static_cast<void>(FindGameSetting(key));
    auto lock = RequireLibraryLock(store.Root());
    const auto entries = store.LoadEntries();
    const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return entry.key == id; });
    if (found == entries.end()) throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist");
    if (found->Damaged())
        throw LibraryError(LibraryErrorCode::corrupt_config, "damaged library entry cannot be configured");
    auto result = LoadGameSettingsUnlocked(found->directory);
    for (const auto& [key, value] : changes.values)
        result.values[key] = value;
    for (const auto& key : unset)
        result.values.erase(key);
    // Only the changes must exist now: an unplugged linked pack must not block unrelated edits.
    ValidateGameSettings(result);
    // A copied data pack lives in storage, so mounting it elsewhere moves its files.
    const auto link = result.values.find("external_dir");
    const bool linked = link != result.values.end() && !std::get<std::string>(link->second).empty();
    const bool remount = changes.values.contains("external_guest_dir") ||
                         std::ranges::find(unset, std::string("external_guest_dir")) != unset.end();
    if (found->metadata && found->metadata->data_dir && !linked && remount) {
        const auto guest = result.values.contains("external_guest_dir")
                               ? std::get<std::string>(result.values.at("external_guest_dir"))
                               : std::string("/sdcard");
        result.values.erase("external_guest_dir");
        MoveDataPack(store, *found, guest);
    }
    SaveGameSettingsUnlocked(found->directory, result);
    return result;
}

LibraryStore::LibraryStore(std::filesystem::path library_root) : root_() {
    if (library_root.empty()) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library root must not be empty");
    }
    root_ = std::filesystem::absolute(std::move(library_root)).lexically_normal();
}

const std::filesystem::path& LibraryStore::Root() const noexcept {
    return root_;
}

std::filesystem::path LibraryStore::EntriesRoot() const {
    return root_ / "library";
}

std::string LibraryStore::NextInstallationId(const std::string_view package) const {
    if (!base::IsValidPackageName(package) || package.find('-') != std::string_view::npos) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "package cannot be used as an installation id");
    }
    std::set<std::uint32_t> occupied;
    const auto collect = [&](const std::filesystem::path& parent) {
        std::error_code error;
        if (!std::filesystem::exists(parent, error)) return;
        for (std::filesystem::directory_iterator it(parent, error), end; !error && it != end; it.increment(error)) {
            if (!it->is_directory(error)) continue;
            if (const auto number = InstallationNumber(PathUtf8(it->path().filename()), package))
                occupied.insert(*number);
        }
        if (error) {
            throw LibraryError(LibraryErrorCode::io_error, "cannot inspect installation ids", parent);
        }
    };
    collect(EntriesRoot());
    std::uint32_t number = 1U;
    while (occupied.contains(number))
        ++number;
    return number == 1U ? std::string(package) : std::string(package) + "-" + std::to_string(number);
}

std::optional<std::string> LibraryStore::ReusableInstallationId(const std::string_view package) const {
    std::map<std::uint32_t, std::string> orphans;
    std::error_code error;
    if (!std::filesystem::exists(EntriesRoot(), error)) return std::nullopt;
    for (std::filesystem::directory_iterator it(EntriesRoot(), error), end; !error && it != end; it.increment(error)) {
        if (!it->is_directory(error)) continue;
        auto name = PathUtf8(it->path().filename());
        const auto number = InstallationNumber(name, package);
        // A removed entry leaves its storage and nothing else.
        if (!number || std::filesystem::exists(it->path() / kInstanceFile) ||
            !std::filesystem::is_directory(LibraryStoragePath(it->path())))
            continue;
        orphans.emplace(*number, std::move(name));
    }
    if (error) {
        throw LibraryError(LibraryErrorCode::io_error, "cannot inspect saves", EntriesRoot());
    }
    for (const auto& [number, id] : orphans) {
        static_cast<void>(number);
        // Open validates the stored package; foreign or damaged storage stays untouched.
        try {
            static_cast<void>(
                runtime::SandboxStore::Open(LibraryStoragePath(EntriesRoot() / Utf8Path(id)), id, package));
            return id;
        } catch (const runtime::VfsError&) {
        }
    }
    return std::nullopt;
}

std::vector<LibraryEntry> LibraryStore::LoadEntries() const {
    std::vector<LibraryEntry> entries;
    std::error_code error;
    std::filesystem::create_directories(EntriesRoot(), error);
    if (error) {
        throw LibraryError(LibraryErrorCode::io_error, "cannot create game library", EntriesRoot());
    }
    auto cleanup_lock = TryLibraryLock(root_);
    std::vector<std::filesystem::path> stale_imports;
    for (std::filesystem::directory_iterator iterator(EntriesRoot(), error), end; !error && iterator != end;
         iterator.increment(error)) {
        if (cleanup_lock && iterator->is_directory(error) &&
            ImportTemporaryKey(PathUtf8(iterator->path().filename()))) {
            stale_imports.push_back(iterator->path());
        }
    }
    if (error) {
        throw LibraryError(LibraryErrorCode::io_error, "cannot inspect import temporary directories", EntriesRoot());
    }
    for (const auto& stale : stale_imports) {
        try {
            RemoveTree(stale);
        } catch (const std::exception& exception) {
            throw LibraryError(LibraryErrorCode::io_error,
                               std::string("cannot clean stale import: ") + exception.what(), stale);
        }
    }
    for (std::filesystem::directory_iterator iterator(EntriesRoot(), error), end; !error && iterator != end;
         iterator.increment(error)) {
        if (!iterator->is_directory(error)) {
            if (error) break;
            continue;
        }
        const auto key = PathUtf8(iterator->path().filename());
        if (ImportTemporaryKey(key)) continue;
        // Storage alone is what a removed entry leaves for the next import.
        if (!std::filesystem::exists(iterator->path() / kInstanceFile) &&
            std::filesystem::is_directory(LibraryStoragePath(iterator->path())))
            continue;
        LibraryEntry entry;
        entry.key = key;
        entry.directory = iterator->path();
        try {
            auto metadata = DecodeMetadata(ReadText(iterator->path() / kInstanceFile));
            const auto expected_prefix = metadata.package + "-";
            if (key != metadata.package && !key.starts_with(expected_prefix))
                throw std::runtime_error("metadata package does not match installation id");
            if (!std::filesystem::is_regular_file(LibraryApkPath(iterator->path()))) {
                throw std::runtime_error("library APK copy is missing");
            }
            if (metadata.data_dir) {
                entry.external_dir = LibraryStorageDirectory(iterator->path(), *metadata.data_dir).lexically_normal();
                entry.external_guest_dir = *metadata.data_dir;
                entry.external_owned = true;
            }
            entry.metadata = std::move(metadata);
            entry.icon_png = ReadIcon(LibraryIconPath(iterator->path()));
        } catch (const std::exception& exception) {
            entry.damage_reason = exception.what();
        }
        entries.push_back(std::move(entry));
    }
    if (error) {
        throw LibraryError(LibraryErrorCode::io_error, "cannot enumerate game library", EntriesRoot());
    }
    std::sort(entries.begin(), entries.end(), [](const LibraryEntry& left, const LibraryEntry& right) {
        const auto& left_name = left.metadata ? left.metadata->display_name : left.key;
        const auto& right_name = right.metadata ? right.metadata->display_name : right.key;
        if (left_name != right_name) return left_name < right_name;
        return left.key < right.key;
    });
    return entries;
}

namespace {

// Hashed here, on the import thread, so a diagnostic report need not wait for it. Reports compute a missing one.
void RecordApkSha256(const std::filesystem::path& entry_directory) noexcept {
    try {
        static_cast<void>(LibraryApkSha256(entry_directory));
    } catch (...) { /* never a reason to refuse the game */
    }
}
void WriteIcon(const std::filesystem::path& path, const std::span<const std::byte> png) {
    std::ofstream icon(path, std::ios::binary | std::ios::trunc);
    if (!icon) throw std::runtime_error("cannot create icon cache");
    icon.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    if (!icon) throw std::runtime_error("cannot write icon cache");
}
}  // namespace

std::string LibraryStore::Import(const LibraryImport& request, bool new_instance, ImportProgress* progress) {
    ValidateMetadata(request.metadata);
    ValidateExternalGuestDirectory(request.external_guest_dir);
    if (request.external_dir.has_value() && !request.external_dir->is_absolute()) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library external directory must be absolute");
    }
    const bool copy_data = request.external_dir.has_value() && request.external_mode == ExternalDataMode::copy;
    // Copying can take minutes; it runs before the library lock is taken.
    std::optional<StagedExternalData> staged_data;
    if (copy_data) staged_data.emplace(root_, *request.external_dir, progress);
    const bool move_data = request.external_dir.has_value() && request.external_mode == ExternalDataMode::move;
    const bool owned_data = copy_data || move_data;
    auto library_lock = RequireLibraryLock(root_);
    GameSettings initial_settings;
    if (request.external_dir.has_value() && request.external_mode == ExternalDataMode::link) {
        initial_settings.values["external_dir"] = PathUtf8(*request.external_dir);
        if (request.external_guest_dir != "/sdcard")
            initial_settings.values["external_guest_dir"] = request.external_guest_dir;
    }
    if (request.device_preset) initial_settings.values["device_preset"] = *request.device_preset;
    ValidateGameSettings(initial_settings);
    auto metadata = request.metadata;
    metadata.data_dir.reset();
    if (owned_data) metadata.data_dir = request.external_guest_dir;
    std::error_code error;
    if (!std::filesystem::is_regular_file(request.source_apk, error) || error) {
        throw LibraryError(LibraryErrorCode::not_found, "source APK is unavailable", request.source_apk);
    }
    std::filesystem::create_directories(EntriesRoot(), error);
    if (error) {
        throw LibraryError(LibraryErrorCode::io_error, "cannot create game library", EntriesRoot());
    }
    if (!new_instance) {
        for (const auto& entry : std::filesystem::directory_iterator(EntriesRoot())) {
            if (!entry.is_directory() || !std::filesystem::exists(entry.path() / kInstanceFile)) continue;
            const auto key = PathUtf8(entry.path().filename());
            bool duplicate = key == metadata.package || key.starts_with(metadata.package + "-");
            try {
                duplicate =
                    duplicate || DecodeMetadata(ReadText(entry.path() / kInstanceFile)).package == metadata.package;
            } catch (const std::exception&) { /* Unrelated damaged entries remain visible and occupied. */
            }
            if (duplicate)
                throw LibraryError(LibraryErrorCode::duplicate_package,
                                   "duplicate_package: use --new-instance to import another instance", entry.path());
        }
    }
    static std::atomic_uint64_t next_import_token{};
    std::filesystem::path temporary;
    for (;;) {
        const auto token = next_import_token.fetch_add(1U, std::memory_order_relaxed);
        temporary = EntriesRoot() / ("." + metadata.package + "." + std::to_string(token) + ".importing");
        error.clear();
        if (std::filesystem::create_directory(temporary, error)) break;
        if (error) {
            throw LibraryError(LibraryErrorCode::io_error, "cannot reserve import temporary directory", temporary);
        }
    }
    std::filesystem::path target;
    std::vector<std::filesystem::path> published;
    try {
        std::filesystem::create_directory(temporary / "app");
        std::filesystem::copy_file(request.source_apk, LibraryApkPath(temporary), std::filesystem::copy_options::none);
        RecordApkSha256(temporary);
        if (!request.icon_png.empty()) WriteIcon(LibraryIconPath(temporary), request.icon_png);
        const auto pack = temporary / "data";
        if (staged_data) staged_data->Publish(pack);
        if (move_data) std::filesystem::rename(*request.external_dir, pack);
        if (owned_data) EscapeTree(pack);
        WriteText(temporary / "instance.toml.pending", EncodeMetadata(metadata));
        if (!initial_settings.values.empty()) SaveGameSettingsUnlocked(temporary, initial_settings);
        // Last point where a cancel request discards the import.
        ThrowIfImportCancelled(progress);
        // Storage left by a removed entry is adopted, keeping the id, saves and identity.
        if (const auto reused = ReusableInstallationId(metadata.package)) {
            target = EntriesRoot() / Utf8Path(*reused);
            if (owned_data) MergeDirectory(pack, LibraryStorageDirectory(target, request.external_guest_dir));
            for (const auto* name : {"app", "settings.toml"}) {
                if (!std::filesystem::exists(temporary / name)) continue;
                std::filesystem::rename(temporary / name, target / name);
                published.push_back(target / name);
            }
            // instance.toml makes the entry visible, so it goes last.
            std::filesystem::rename(temporary / "instance.toml.pending", target / kInstanceFile);
            published.clear();
            RemoveTree(temporary);
        } else {
            const auto installation_id = NextInstallationId(metadata.package);
            target = EntriesRoot() / installation_id;
            static_cast<void>(
                runtime::SandboxStore::Create(LibraryStoragePath(temporary), installation_id, metadata.package));
            if (owned_data) MergeDirectory(pack, LibraryStorageDirectory(temporary, request.external_guest_dir));
            std::filesystem::rename(temporary / "instance.toml.pending", temporary / kInstanceFile);
            std::filesystem::rename(temporary, target);
        }
    } catch (const std::exception& exception) {
        std::error_code cleanup_error;
        for (const auto& path : published)
            static_cast<void>(std::filesystem::remove_all(path, cleanup_error));
        static_cast<void>(std::filesystem::remove_all(temporary, cleanup_error));
        if (dynamic_cast<const LibraryError*>(&exception) != nullptr) throw;
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot import game: ") + exception.what(), target);
    }
    return PathUtf8(target.filename());
}

void LibraryStore::Replace(const std::string_view key, const LibraryImport& request, ImportProgress* progress) {
    ValidateMetadata(request.metadata);
    ValidateExternalGuestDirectory(request.external_guest_dir);
    if (!SafeEntryKey(key)) throw LibraryError(LibraryErrorCode::invalid_argument, "library entry key is unsafe");
    if (request.external_dir.has_value() && !request.external_dir->is_absolute()) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library external directory must be absolute");
    }
    const bool replace_data = request.external_dir.has_value();
    const bool owned_data = replace_data && request.external_mode != ExternalDataMode::link;
    std::optional<StagedExternalData> staged_data;
    if (replace_data && request.external_mode == ExternalDataMode::copy)
        staged_data.emplace(root_, *request.external_dir, progress);
    auto library_lock = RequireLibraryLock(root_);
    const auto target = EntriesRoot() / Utf8Path(key);
    std::error_code error;
    if (!std::filesystem::is_directory(target, error) || error)
        throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist", target);
    LibraryMetadata previous;
    try {
        previous = DecodeMetadata(ReadText(target / kInstanceFile));
        if (previous.package != request.metadata.package)
            throw LibraryError(LibraryErrorCode::invalid_argument, "replacement APK is another package", target);
    } catch (const LibraryError&) {
        throw;
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::corrupt_config,
                           std::string("damaged library entry cannot be replaced: ") + exception.what(), target);
    }
    // Held through the swap; the library lock also keeps a new launch out.
    const auto running = TryRunningLock(*this, key);
    if (!running)
        throw LibraryError(LibraryErrorCode::running,
                           "instance_running: game is running; stop it before replacing this instance",
                           UiMessage{"host.error.gameRunning"}, target);
    if (replace_data && request.external_mode != ExternalDataMode::copy) {
        if (!std::filesystem::is_directory(*request.external_dir))
            throw LibraryError(LibraryErrorCode::not_found, "external data directory is unavailable",
                               *request.external_dir);
        const auto relative = std::filesystem::weakly_canonical(*request.external_dir)
                                  .lexically_relative(std::filesystem::weakly_canonical(target));
        if (!relative.empty() && *relative.begin() != "..")
            throw LibraryError(LibraryErrorCode::invalid_argument, "replacement data must be outside the entry",
                               *request.external_dir);
    }
    auto metadata = request.metadata;
    // Without new data the copied pack, if any, stays where it is.
    metadata.data_dir = replace_data ? std::nullopt : previous.data_dir;
    if (owned_data) metadata.data_dir = request.external_guest_dir;
    GameSettings settings;
    const bool replace_settings = replace_data || request.device_preset.has_value();
    if (replace_settings) settings = LoadGameSettingsUnlocked(target);
    if (request.device_preset) {
        settings.values.try_emplace("device_preset", *request.device_preset);
        ValidateGameSettings(settings);
    }
    if (replace_data) {
        settings.values.erase("external_dir");
        settings.values.erase("external_guest_dir");
        if (request.external_mode == ExternalDataMode::link) {
            settings.values["external_dir"] = PathUtf8(*request.external_dir);
            if (request.external_guest_dir != "/sdcard")
                settings.values["external_guest_dir"] = request.external_guest_dir;
        }
    }
    if (!std::filesystem::is_regular_file(request.source_apk, error) || error)
        throw LibraryError(LibraryErrorCode::not_found, "source APK is unavailable", request.source_apk);
    static std::atomic_uint64_t next_replace_token{};
    std::filesystem::path temporary;
    for (;;) {
        const auto token = next_replace_token.fetch_add(1U, std::memory_order_relaxed);
        temporary = EntriesRoot() / ("." + std::string(key) + ".replace-" + std::to_string(token) + ".importing");
        error.clear();
        if (std::filesystem::create_directory(temporary, error)) break;
        if (error)
            throw LibraryError(LibraryErrorCode::io_error, "cannot reserve import temporary directory", temporary);
    }
    // Keep backups inside the entry: interrupted/failed recovery must never be
    // swept as an abandoned .importing directory. The running lock stays in place.
    const auto backup = target / ".replace-backup";

    struct Swap {
        std::filesystem::path name;
        bool backed_up{};
        bool published{};
    };

    std::vector<Swap> swaps{{"app"}, {"instance.toml"}};
    if (replace_settings) {
        swaps.push_back({"settings.toml"});
        swaps.push_back({"settings.toml.bak"});
    }
    bool backup_created = false;
    const auto pack = temporary / "data";
    try {
        std::filesystem::create_directory(temporary / "app");
        std::filesystem::copy_file(request.source_apk, LibraryApkPath(temporary), std::filesystem::copy_options::none);
        RecordApkSha256(temporary);
        if (!request.icon_png.empty()) WriteIcon(LibraryIconPath(temporary), request.icon_png);
        if (staged_data) staged_data->Publish(pack);
        if (replace_data && request.external_mode == ExternalDataMode::move)
            std::filesystem::rename(*request.external_dir, pack);
        if (owned_data) EscapeTree(pack);
        WriteText(temporary / kInstanceFile, EncodeMetadata(metadata));
        if (replace_settings) SaveGameSettingsUnlocked(temporary, settings);
        // Last point where a cancel request leaves the instance untouched.
        ThrowIfImportCancelled(progress);
        if (!std::filesystem::create_directory(backup))
            throw std::runtime_error("previous replacement backup needs recovery");
        backup_created = true;
        try {
            for (auto& swap : swaps) {
                if (std::filesystem::exists(target / swap.name)) {
                    std::filesystem::rename(target / swap.name, backup / swap.name);
                    swap.backed_up = true;
                }
                if (std::filesystem::exists(temporary / swap.name)) {
                    std::filesystem::rename(temporary / swap.name, target / swap.name);
                    swap.published = true;
                }
            }
        } catch (...) {
            for (auto it = swaps.rbegin(); it != swaps.rend(); ++it) {
                if (it->published) std::filesystem::rename(target / it->name, temporary / it->name);
                if (it->backed_up) std::filesystem::rename(backup / it->name, target / it->name);
            }
            std::filesystem::remove(backup);
            backup_created = false;
            throw;
        }
        // Publication has succeeded. A cleanup error must not report a failed update.
        static_cast<void>(std::filesystem::remove_all(backup, error));
        backup_created = false;
        // New data lands like files copied onto a phone: same names are replaced, the rest stays.
        if (owned_data) MergeDirectory(pack, LibraryStorageDirectory(target, request.external_guest_dir));
        static_cast<void>(std::filesystem::remove_all(temporary, error));
    } catch (const LibraryError&) {
        if (std::filesystem::exists(temporary)) RemoveTree(temporary);
        throw;
    } catch (const std::exception& exception) {
        std::error_code cleanup_error;
        static_cast<void>(std::filesystem::remove_all(temporary, cleanup_error));
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot replace game: ") + exception.what(),
                           backup_created ? backup : target);
    }
}

void LibraryStore::Remove(const std::string_view key, const bool delete_saves) {
    auto library_lock = RequireLibraryLock(root_);
    if (!SafeEntryKey(key)) {
        throw LibraryError(LibraryErrorCode::invalid_argument, "library entry key is unsafe");
    }
    const auto target = EntriesRoot() / Utf8Path(key);
    std::error_code error;
    // Storage left by an earlier removal is not an entry.
    if (!std::filesystem::is_directory(target, error) || error ||
        (!std::filesystem::exists(target / kInstanceFile) && std::filesystem::exists(LibraryStoragePath(target)))) {
        throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist", target);
    }
    auto running = TryRunningLock(*this, key);
    if (!running)
        throw LibraryError(LibraryErrorCode::running,
                           "instance_running: game is running; stop it before removing this instance", target);
    // The storage that stays must hold the data an interrupted import set aside.
    if (!delete_saves) RecoverGameData(target);
    // The library lock prevents another launch while the directory is removed.
    running.reset();
    try {
        if (delete_saves) {
            RemoveTree(target);
            return;
        }
        // Everything but storage and the play history goes, so a later import of the game goes on with both;
        // instance.toml last, so a failure leaves a visible entry to retry.
        std::vector<std::filesystem::path> doomed;
        for (const auto& child : std::filesystem::directory_iterator(target)) {
            const auto name = child.path().filename();
            if (name != "storage" && name != "play" && name != kInstanceFile) doomed.push_back(child.path());
        }
        for (const auto& path : doomed)
            RemoveTree(path);
        RemoveTree(target / kInstanceFile);
        // Nothing to keep: the directory goes too.
        if (!std::filesystem::exists(LibraryStoragePath(target))) RemoveTree(target);
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot remove library entry: ") + exception.what(),
                           target);
    }
}

void LibraryStore::ClearSaves(const std::string_view key) {
    auto library_lock = RequireLibraryLock(root_);
    const auto entries = LoadEntries();
    const auto found =
        std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return entry.key == key; });
    if (found == entries.end()) throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist");
    if (found->Damaged() || !found->metadata) {
        throw LibraryError(LibraryErrorCode::corrupt_config, "damaged library entry cannot clear its saves",
                           found->directory);
    }
    // Held through the clear; the library lock also keeps a new launch out.
    const auto running = TryRunningLock(*this, key);
    if (!running)
        throw LibraryError(LibraryErrorCode::running,
                           "instance_running: game is running; stop it before clearing its saves", found->directory);
    RecoverGameData(found->directory);
    const auto storage = LibraryStoragePath(found->directory);
    // A copied data pack is game data, not a save.
    std::vector<std::string> keep;
    if (found->metadata->data_dir) keep.push_back(*found->metadata->data_dir);
    try {
        runtime::SandboxStore::Open(storage, key, found->metadata->package)->Clear(keep);
        // Cleared data is gone for good, the copy kept for undoing an import included.
        DiscardGameDataBackup(found->directory);
    } catch (const runtime::VfsError& error) {
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot clear saves: ") + error.what(), storage);
    }
}

}  // namespace ogplay::app
