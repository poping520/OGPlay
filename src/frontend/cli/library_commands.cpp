#include "library_commands.h"
#include "output.h"
#include "ogplay/app/apk_inspect.h"
#include "ogplay/app/archive_import.h"
#include "ogplay/app/data_hint.h"
#include "ogplay/app/diagnostic_report.h"
#include "ogplay/app/game_data.h"
#include "ogplay/app/game_run.h"
#include "ogplay/app/host.h"
#include "ogplay/app/json.h"
#include "ogplay/app/library.h"
#include "ogplay/app/play_history.h"
#include "ogplay/app/run_report.h"
#include <algorithm>
#include <charconv>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>

namespace ogplay::cli {
namespace {
using namespace ogplay::app;

std::filesystem::path Path(std::string_view text) {
    if (text.empty()) throw std::invalid_argument("path must not be empty");
    return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::string Text(const std::filesystem::path& path) {
    auto text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

using Value = JsonWriter::Value;

Value SettingJson(JsonWriter& writer, const SettingValue& value) {
    return std::visit(
        [&](const auto& v) -> Value {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>)
                return writer.Bool(v);
            else if constexpr (std::is_same_v<T, std::uint32_t>)
                return writer.UnsignedInteger(v);
            else
                return writer.String(v);
        },
        value);
}

bool CliSettingAvailable(std::string_view key) {
    return (key != "angle_backend" && key != "gpu_adapter") || HostPlatformName() == "Windows";
}

const SettingDefinition& CliGameSetting(std::string_view key) {
    if (!CliSettingAvailable(key)) throw std::invalid_argument(std::string(key) + " is only supported on Windows");
    return FindGameSetting(key);
}

Value SettingsJson(JsonWriter& writer, const GameSettings& saved, const LibraryConfig& config,
                   const LibraryEntry& entry) {
    const auto result = writer.Object(), values = writer.Object(), effective = writer.Object(),
               definitions = writer.Array();
    for (const auto& [key, value] : saved.values)
        if (CliSettingAvailable(key)) writer.Add(values, key, SettingJson(writer, value));
    for (const auto& field : GameSettingDefinitions()) {
        if (!CliSettingAvailable(field.key)) continue;
        writer.Add(effective, field.key, SettingJson(writer, EffectiveGameSetting(saved, config, entry, field.key)));
        const auto item = writer.Object();
        writer.AddString(item, "key", field.key);
        writer.AddString(item, "group", field.group);
        writer.AddString(item, "label", field.label);
        writer.AddString(item, "pending", field.pending);
        writer.Add(item, "default", SettingJson(writer, field.initial));
        writer.AddUnsignedInteger(item, "minimum", field.minimum);
        writer.AddUnsignedInteger(item, "maximum", field.maximum);
        const auto choices = writer.Array();
        for (const auto& choice : field.choices)
            writer.Append(choices, writer.String(choice));
        writer.Add(item, "choices", choices);
        writer.AddBool(item, "directory", field.directory);
        writer.Append(definitions, item);
    }
    writer.Add(result, "values", values);
    writer.Add(result, "effective", effective);
    writer.Add(result, "definitions", definitions);
    return result;
}

SettingValue ParseValue(std::string_view key, std::string_view text) {
    const auto& field = CliGameSetting(key);
    if (std::holds_alternative<bool>(field.initial)) {
        if (text != "true" && text != "false")
            throw std::invalid_argument(std::string(key) + ": expected true or false");
        return text == "true";
    }
    if (std::holds_alternative<std::uint32_t>(field.initial)) {
        std::uint32_t value{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || text.empty())
            throw std::invalid_argument(std::string(key) + ": expected an unsigned integer");
        return value;
    }
    return std::string(text);
}

std::string_view Fallback(ApplicationVisualFallback value) {
    constexpr std::string_view names[]{
        "icon_attribute_missing",   "icon_resources_unavailable",  "icon_resource_missing",   "icon_path_unsupported",
        "icon_entry_unavailable",   "icon_decode_failed",          "label_attribute_missing", "label_literal_empty",
        "label_control_characters", "label_resources_unavailable", "label_resource_missing"};
    return names[static_cast<std::size_t>(value)];
}

Value GameDataItemsJson(JsonWriter& writer, const std::vector<GameDataItem>& items) {
    const auto result = writer.Array();
    for (const auto& item : items) {
        const auto value = writer.Object();
        writer.AddString(value, "name", item.name);
        writer.AddBool(value, "directory", item.directory);
        writer.AddUnsignedInteger(value, "files", item.files);
        writer.AddUnsignedInteger(value, "bytes", item.bytes);
        writer.Append(result, value);
    }
    return result;
}

Value GameDataJson(JsonWriter& writer, const GameDataCandidate& candidate) {
    const auto result = writer.Object();
    if (candidate.archive.empty())
        writer.AddNull(result, "archive");
    else
        writer.AddString(result, "archive", candidate.archive);
    writer.AddString(result, "root", candidate.root.empty() ? "." : candidate.root);
    if (candidate.package.empty())
        writer.AddNull(result, "package");
    else
        writer.AddString(result, "package", candidate.package);
    writer.AddUnsignedInteger(result, "files", candidate.files);
    writer.AddUnsignedInteger(result, "bytes", candidate.bytes);
    writer.AddBool(result, "device_identity", candidate.android_id.has_value());
    writer.Add(result, "entries", GameDataItemsJson(writer, candidate.entries));
    return result;
}

// The game data packed with a game, prepared before the game is added so a bad backup stops the import.
std::optional<StagedGameData> StageAttached(const LibraryStore& store, std::string_view package, GameDataSource* source,
                                            bool wanted) {
    if (!wanted) return std::nullopt;
    if (!source) throw std::invalid_argument("--with-game-data: no game data of this package was found");
    return StagedGameData(store.Root(), package, *source, source->Candidates().front(), false, nullptr);
}

// What `library import` would take from a game archive before its APK is read (data planned without a package).
Value ArchiveJson(JsonWriter& writer, const std::vector<ImportFile>& files, const ArchivePlan& plan) {
    const auto result = writer.Object();
    writer.AddString(result, "kind", "archive");
    writer.AddUnsignedInteger(result, "files", files.size());
    const auto apks = writer.Array();
    for (const auto index : plan.apks)
        writer.Append(apks, writer.String(files[index].path));
    writer.Add(result, "apks", apks);
    std::uint64_t bytes{};
    for (const auto& item : plan.data)
        bytes += files[item.index].size;
    const auto data = writer.Object();
    const auto mount = ArchiveMount(plan, {});
    if (mount.empty())
        writer.AddNull(data, "guest_dir");
    else
        writer.AddString(data, "guest_dir", mount);
    writer.AddUnsignedInteger(data, "files", plan.data.size());
    writer.AddUnsignedInteger(data, "bytes", bytes);
    writer.Add(result, "data", data);
    const auto extras = writer.Array();
    for (const auto& extra : plan.extras) {
        const auto item = writer.Object();
        writer.AddString(item, "name", extra.name);
        writer.AddUnsignedInteger(item, "files", extra.members.size());
        writer.AddUnsignedInteger(item, "bytes", extra.bytes);
        writer.AddBool(item, "directory", extra.directory);
        writer.Append(extras, item);
    }
    writer.Add(result, "extras", extras);
    return result;
}

// The preset to set for the game, null when the global one serves it; importing never sets it by itself.
void AddRecommendedPreset(JsonWriter& writer, const Value result, const ApkInspection& inspection,
                          const LibraryConfig& config) {
    const auto current = std::get<std::string>(Setting(config, "device_preset"));
    if (const auto preset = RecommendedDevicePreset(inspection.device_presets, current))
        writer.AddString(result, "recommended_device_preset", *preset);
    else
        writer.AddNull(result, "recommended_device_preset");
}

Value InspectJson(JsonWriter& writer, const ApkInspection& inspection, const LibraryConfig& config) {
    const auto result = writer.Object();
    writer.AddString(result, "path", Text(inspection.source_apk));
    writer.AddString(result, "package", inspection.manifest.package);
    writer.AddString(result, "display_name", inspection.display_name);
    writer.AddUnsignedInteger(result, "version_code", inspection.manifest.version_code);
    writer.AddString(result, "version_name", inspection.manifest.version_name.value_or(""));
    if (inspection.manifest.min_sdk)
        writer.AddUnsignedInteger(result, "min_sdk", *inspection.manifest.min_sdk);
    else
        writer.AddNull(result, "min_sdk");
    if (inspection.manifest.target_sdk)
        writer.AddUnsignedInteger(result, "target_sdk", *inspection.manifest.target_sdk);
    else
        writer.AddNull(result, "target_sdk");
    const auto abis = writer.Array(), fallbacks = writer.Array(), notes = writer.Array();
    for (const auto& abi : inspection.abis)
        writer.Append(abis, writer.String(abi));
    for (const auto fallback : inspection.visual_fallbacks)
        writer.Append(fallbacks, writer.String(Fallback(fallback)));
    for (const auto& note : inspection.profile_notes)
        writer.Append(notes, writer.String(note));
    writer.Add(result, "abis", abis);
    writer.Add(result, "visual_fallbacks", fallbacks);
    writer.Add(result, "profile_notes", notes);
    writer.AddBool(result, "has_icon", !inspection.icon_png.empty());
    if (inspection.profile)
        writer.AddString(result, "profile_id", inspection.profile->profile_id);
    else
        writer.AddNull(result, "profile_id");
    AddRecommendedPreset(writer, result, inspection, config);
    return result;
}

// One installation as the GUI list sees it: settings resolve the data pack and
// unreadable settings damage the entry.
struct EntryState final {
    LibraryEntry entry;
    std::optional<LastRunReport> last_run;
    bool running{}, data_missing{}, attention{}, launchable{};
};

EntryState LoadEntryState(const LibraryStore& store, LibraryEntry entry) {
    try {
        entry = EffectiveGameEntry(entry, LoadGameSettings(entry.directory));
    } catch (const LibraryError& error) {
        if (error.Code() == LibraryErrorCode::busy) throw;
        entry.damage_reason = error.what();
    } catch (const std::exception& error) {
        entry.damage_reason = error.what();
    }
    EntryState state;
    state.running = store.IsRunning(entry.key);
    std::error_code missing_error;
    state.data_missing = entry.external_dir.has_value() &&
                         (!std::filesystem::is_directory(*entry.external_dir, missing_error) || missing_error);
    const bool problem = entry.Damaged() || !entry.metadata || state.data_missing;
    // GUI-23: a failed last run puts a launchable entry under attention too.
    state.last_run = LoadLastRunReport(LibraryRunPath(entry.directory) / "last-run.json");
    state.attention = problem || (state.last_run && LastRunFailed(*state.last_run, state.running));
    state.launchable = !problem && !state.running;
    state.entry = std::move(entry);
    return state;
}

// Most pressing condition first, so one value explains why an entry is not ready.
std::string_view Status(const EntryState& state) {
    if (state.running) return "running";
    if (state.entry.Damaged() || !state.entry.metadata) return "damaged";
    if (state.data_missing) return "data_missing";
    if (state.attention) return "last_run_failed";
    return "ready";
}

// What `library list` prints per entry; `library show` has the rest.
Value EntrySummaryJson(JsonWriter& writer, const EntryState& state) {
    const auto& entry = state.entry;
    const auto item = writer.Object();
    writer.AddString(item, "installation_id", entry.key);
    if (entry.metadata) {
        writer.AddString(item, "package", entry.metadata->package);
        writer.AddString(item, "display_name", entry.metadata->display_name);
        writer.AddString(item, "version_name", entry.metadata->version_name);
    } else {
        writer.AddNull(item, "package");
        writer.AddNull(item, "display_name");
        writer.AddNull(item, "version_name");
    }
    writer.AddString(item, "status", Status(state));
    return item;
}

Value EntryJson(JsonWriter& writer, const EntryState& state) {
    const auto& entry = state.entry;
    const auto item = writer.Object();
    writer.AddString(item, "installation_id", entry.key);
    writer.AddString(item, "directory", Text(entry.directory));
    writer.AddBool(item, "damaged", entry.Damaged());
    if (entry.damage_reason) writer.AddString(item, "damage_reason", *entry.damage_reason);
    if (entry.metadata) {
        writer.AddString(item, "package", entry.metadata->package);
        writer.AddString(item, "display_name", entry.metadata->display_name);
        const auto names = writer.Object();
        for (const auto& [locale, name] : entry.metadata->localized_names)
            writer.AddString(names, locale, name);
        writer.Add(item, "localized_names", names);
        writer.AddUnsignedInteger(item, "version_code", entry.metadata->version_code);
        writer.AddString(item, "version_name", entry.metadata->version_name);
    }
    writer.AddBool(item, "running", state.running);
    writer.AddBool(item, "data_missing", state.data_missing);
    writer.AddBool(item, "launchable", state.launchable);
    writer.AddBool(item, "attention", state.attention);
    writer.AddString(item, "status", Status(state));
    writer.AddString(item, "log", Text(LibraryRunPath(entry.directory) / "last-run.log"));
    if (state.last_run)
        writer.Add(item, "last_run", LastRunJson(writer, *state.last_run, state.running));
    else
        writer.AddNull(item, "last_run");
    writer.Add(item, "play", PlayTotalsJson(writer, LoadPlayTotals(LibraryPlayPath(entry.directory))));
    return item;
}

// An installation id wins; otherwise the package must name exactly one installation.
LibraryEntry ResolveEntry(const LibraryStore& store, std::string_view id_or_package) {
    const auto entries = store.LoadEntries();
    for (const auto& entry : entries)
        if (entry.key == id_or_package) return entry;
    std::vector<const LibraryEntry*> matches;
    for (const auto& entry : entries)
        if (entry.metadata && entry.metadata->package == id_or_package) matches.push_back(&entry);
    if (matches.size() == 1) return *matches.front();
    if (matches.empty())
        throw LibraryError(LibraryErrorCode::not_found, "no installation id or package matches " +
                                                            std::string(id_or_package) +
                                                            "; run library list to see installations");
    std::string ids;
    for (const auto* match : matches)
        ids += (ids.empty() ? "" : ", ") + match->key;
    throw std::invalid_argument("package " + std::string(id_or_package) + " has several installations (" + ids +
                                "); pass an installation id");
}
}  // namespace

int RunLibraryCommand(std::span<const char* const> raw_args) {
    // --human/-h may appear anywhere after `library`; output is one JSON line otherwise.
    bool human{};
    std::vector<const char*> kept;
    for (const auto* arg : raw_args) {
        const std::string_view text{arg};
        if (text == "--human" || text == "-h")
            human = true;
        else
            kept.push_back(arg);
    }
    const std::span<const char* const> args{kept};
    std::size_t index{};
    auto root = std::optional<std::filesystem::path>{};
    if (index < args.size() && std::string_view(args[index]) == "--library-root") {
        if (++index == args.size()) throw std::invalid_argument("--library-root requires <dir>");
        root = Path(args[index++]);
    }
    if (index == args.size())
        throw std::invalid_argument("library requires list|show|inspect|import|remove|settings|data-hint|run");
    const std::string_view command = args[index++];
    const auto require = [&]() -> std::string_view {
        if (index == args.size())
            throw std::invalid_argument("incomplete library " + std::string(command) + " command; see --help");
        return args[index++];
    };
    const auto end = [&] {
        if (index != args.size()) throw std::invalid_argument("unknown library argument: " + std::string(args[index]));
    };
    LibraryStore store(root ? *root : app::DefaultLibraryRoot());
    JsonWriter writer;
    Value result;
    if (command == "list") {
        std::string_view filter = "all";
        if (index < args.size()) {
            if (require() != "--filter")
                throw std::invalid_argument("library list accepts --filter all|attention|launchable");
            filter = require();
            if (filter != "all" && filter != "attention" && filter != "launchable")
                throw std::invalid_argument("--filter requires all, attention or launchable");
        }
        end();
        result = writer.Array();
        for (auto entry : store.LoadEntries()) {
            const auto state = LoadEntryState(store, std::move(entry));
            if ((filter == "attention" && !state.attention) || (filter == "launchable" && !state.launchable)) continue;
            writer.Append(result, EntrySummaryJson(writer, state));
        }
    } else if (command == "show") {
        const auto id = require();
        end();
        result = EntryJson(writer, LoadEntryState(store, ResolveEntry(store, id)));
    } else if (command == "inspect" || command == "import") {
        const auto source = Path(require());
        std::optional<std::filesystem::path> external;
        std::optional<std::string> inner_apk;
        std::vector<std::string> extras;
        bool new_instance{}, link_external{}, with_game_data{};
        if (command == "inspect")
            end();
        else
            while (index < args.size()) {
                const auto option = require();
                if (option == "--external-dir" && !external)
                    external = Path(require());
                else if (option == "--new-instance" && !new_instance)
                    new_instance = true;
                else if (option == "--link-external" && !link_external)
                    link_external = true;
                else if (option == "--apk" && !inner_apk)
                    inner_apk = std::string(require());
                else if (option == "--with-game-data" && !with_game_data)
                    with_game_data = true;
                else if (option == "--include")
                    extras.emplace_back(require());
                else
                    throw std::invalid_argument("unknown or duplicate import option: " + std::string(option));
            }
        const auto config = LoadLibraryConfig(store.Root());
        const auto profiles =
            config.profiles_dir ? ProfileCatalog::Load(*config.profiles_dir) : ProfileCatalog::LoadBundled();
        if (DetectImportSource(source) == ImportSourceKind::archive) {
            // A game archive: its APK and data are extracted next to the library and the data moved in.
            if (external || link_external) throw std::invalid_argument("--external-dir does not apply to an archive");
            const std::shared_ptr<ImportSource> archive = OpenArchive(source);
            const auto& files = archive->Files();
            auto plan = PlanArchive(files, {});
            if (command == "inspect") {
                result = ArchiveJson(writer, files, plan);
            } else {
                if (plan.apks.empty()) throw std::invalid_argument("the archive holds no APK");
                std::size_t apk = plan.apks.front();
                if (inner_apk) {
                    const auto found = std::find_if(plan.apks.begin(), plan.apks.end(),
                                                    [&](std::size_t at) { return files[at].path == *inner_apk; });
                    if (found == plan.apks.end())
                        throw std::invalid_argument("no such APK in the archive: " + *inner_apk);
                    apk = *found;
                }
                if (!IsValidApkImportSize(files[apk].size))
                    throw std::invalid_argument("APK must be non-empty and smaller than 2 GiB");
                const ImportWorkDirectory work(store.Root());
                const ImportExtraction extraction{apk, work.Path() / "source.apk"};
                archive->Extract(std::span(&extraction, 1), nullptr);
                const auto inspection = InspectApk(extraction.destination, profiles);
                plan = PlanArchive(files, inspection.manifest.package);
                const auto game_data = GameDataSource::FindAttached(archive, inspection.manifest.package, store.Root());
                if (game_data) ExcludeGameData(plan, files, *game_data);
                auto staged = StageAttached(store, inspection.manifest.package, game_data.get(), with_game_data);
                const auto mount = ExtractArchiveData(*archive, plan, extras, work.Path() / "data", nullptr);
                const auto request =
                    BuildLibraryImport(inspection, mount.empty() ? std::nullopt : std::optional(work.Path() / "data"),
                                       app::UtcTimestamp(), mount.empty() ? "/sdcard" : mount, ExternalDataMode::move);
                const auto id = store.Import(request, new_instance);
                if (staged) static_cast<void>(ImportGameData(store, id, std::move(*staged), true));
                result = writer.Object();
                writer.AddString(result, "installation_id", id);
                writer.AddString(result, "package", inspection.manifest.package);
                AddRecommendedPreset(writer, result, inspection, config);
                writer.AddBool(result, "game_data_found", game_data != nullptr);
                writer.AddBool(result, "game_data_imported", staged.has_value());
                writer.AddString(result, "apk", files[apk].path);
                if (mount.empty())
                    writer.AddNull(result, "external_guest_dir");
                else
                    writer.AddString(result, "external_guest_dir", mount);
            }
        } else {
            if (inner_apk || !extras.empty()) throw std::invalid_argument("--apk and --include apply to an archive");
            const auto inspection = InspectApk(source, profiles);
            if (command == "inspect")
                result = InspectJson(writer, inspection, config);
            else {
                if (link_external && !external) throw std::invalid_argument("--link-external requires --external-dir");
                const auto request =
                    BuildLibraryImport(inspection, external, app::UtcTimestamp(), "/sdcard",
                                       link_external ? ExternalDataMode::link : ExternalDataMode::copy);
                std::unique_ptr<GameDataSource> game_data;
                if (external)
                    game_data = GameDataSource::FindAttached(OpenDataDirectory(*external, store.Root(), true),
                                                             inspection.manifest.package, store.Root());
                auto staged = StageAttached(store, inspection.manifest.package, game_data.get(), with_game_data);
                const auto id = store.Import(request, new_instance);
                if (staged) static_cast<void>(ImportGameData(store, id, std::move(*staged), true));
                result = writer.Object();
                writer.AddString(result, "installation_id", id);
                writer.AddString(result, "package", inspection.manifest.package);
                AddRecommendedPreset(writer, result, inspection, config);
                writer.AddBool(result, "game_data_found", game_data != nullptr);
                writer.AddBool(result, "game_data_imported", staged.has_value());
            }
        }
    } else if (command == "remove") {
        const auto id = require();
        if (require() != "--yes")
            throw std::invalid_argument(
                "library remove requires --yes; deletes library-owned data, keeps saves and linked external data");
        bool delete_saves{};
        if (index < args.size() && std::string_view(args[index]) == "--delete-saves") {
            delete_saves = true;
            ++index;
        }
        end();
        store.Remove(id, delete_saves);
        result = writer.Object();
        writer.AddString(result, "installation_id", id);
        writer.AddBool(result, "removed", true);
    } else if (command == "export-data") {
        const auto id = ResolveEntry(store, require()).key;
        const auto destination = Path(require());
        end();
        const auto exported = ExportGameData(store, id, destination, app::UtcTimestamp());
        result = writer.Object();
        writer.AddString(result, "installation_id", id);
        writer.AddString(result, "path", Text(destination));
        writer.AddUnsignedInteger(result, "files", exported.files);
        writer.AddUnsignedInteger(result, "bytes", exported.bytes);
    } else if (command == "import-data") {
        const auto entry = ResolveEntry(store, require());
        const auto source = Path(require());
        std::optional<std::string> root;
        bool confirmed{}, other_package{}, keep_identity{};
        while (index < args.size()) {
            const auto option = require();
            if (option == "--yes" && !confirmed)
                confirmed = true;
            else if (option == "--root" && !root)
                root = std::string(require());
            else if (option == "--allow-package-mismatch" && !other_package)
                other_package = true;
            else if (option == "--keep-identity" && !keep_identity)
                keep_identity = true;
            else
                throw std::invalid_argument("unknown or duplicate import-data option: " + std::string(option));
        }
        if (!entry.metadata) throw LibraryError(LibraryErrorCode::corrupt_config, "damaged library entry");
        const auto& package = entry.metadata->package;
        const auto game_data = GameDataSource::Open(source, package, store.Root());
        result = writer.Object();
        writer.AddString(result, "installation_id", entry.key);
        if (!confirmed) {
            // What an import would take, for choosing --root.
            const auto candidates = writer.Array();
            for (const auto& candidate : game_data->Candidates())
                writer.Append(candidates, GameDataJson(writer, candidate));
            writer.Add(result, "candidates", candidates);
            writer.Add(result, "entries",
                       GameDataItemsJson(writer, game_data->List({}).value_or(std::vector<GameDataItem>{})));
            Write(stdout, writer.Serialize(result, human) + "\n");
            throw std::invalid_argument(
                "library import-data requires --yes; it replaces the game's whole data directory");
        }
        if (!root && game_data->Candidates().empty()) {
            std::string names;
            const auto top = game_data->List({}).value_or(std::vector<GameDataItem>{});
            for (const auto& item : top)
                names.append(names.empty() ? "" : ", ").append(item.name).append(item.directory ? "/" : "");
            throw std::invalid_argument("cannot tell which directory is /data/data/" + package +
                                        "; name it with --root <dir> (\".\" is the top: " + names + ")");
        }
        const auto candidate = !root          ? game_data->Candidates().front()
                               : *root == "." ? game_data->At({})
                                              : game_data->At(*root);
        StagedGameData staged(store.Root(), package, *game_data, candidate, other_package, nullptr);
        const auto undo = ImportGameData(store, entry.key, std::move(staged), !keep_identity);
        writer.Add(result, "source", GameDataJson(writer, candidate));
        writer.AddUnsignedInteger(result, "skipped", game_data->Skipped());
        writer.AddBool(result, "undo_available", undo);
    } else if (command == "undo-import-data") {
        const auto id = ResolveEntry(store, require()).key;
        if (require() != "--yes")
            throw std::invalid_argument(
                "library undo-import-data requires --yes; it deletes what was imported and played since");
        end();
        UndoGameDataImport(store, id);
        result = writer.Object();
        writer.AddString(result, "installation_id", id);
        writer.AddBool(result, "undone", true);
    } else if (command == "refresh-icons") {
        end();
        const auto refreshed = store.RefreshIcons();
        result = writer.Object();
        const auto ids = writer.Array();
        for (const auto& id : refreshed)
            writer.Append(ids, writer.String(id));
        writer.Add(result, "refreshed", ids);
    } else if (command == "data-hint") {
        const auto target = require();
        std::optional<std::filesystem::path> picked;
        if (index < args.size() && std::string_view(args[index]) == "--external-dir") {
            ++index;
            picked = Path(require());
        }
        end();
        const auto suggestion = SuggestDataMount(store, ResolveEntry(store, target).key, picked);
        const auto& hint = suggestion.hint;
        const auto strings = [&](const std::vector<std::string>& values) {
            const auto array = writer.Array();
            for (const auto& value : values)
                writer.Append(array, writer.String(value));
            return array;
        };
        result = writer.Object();
        writer.AddString(result, "kind",
                         hint.kind == DataMountHintKind::remount      ? "remount"
                         : hint.kind == DataMountHintKind::needs_data ? "needs_data"
                                                                      : "none");
        writer.AddString(result, "current_guest_dir", suggestion.current_guest_dir);
        if (suggestion.external_dir)
            writer.AddString(result, "external_dir", Text(*suggestion.external_dir));
        else
            writer.AddNull(result, "external_dir");
        writer.AddUnsignedInteger(result, "missing", hint.missing);
        const auto candidates = writer.Array();
        for (const auto& candidate : hint.candidates) {
            const auto item = writer.Object();
            writer.AddString(item, "guest_dir", candidate.guest_dir);
            writer.AddUnsignedInteger(item, "explained", candidate.explained);
            writer.Add(item, "examples", strings(candidate.examples));
            writer.Append(candidates, item);
        }
        writer.Add(result, "candidates", candidates);
        writer.AddString(result, "search_root", hint.search_root);
        writer.Add(result, "examples", strings(hint.examples));
    } else if (command == "report") {
        const auto target = require();
        end();
        const auto report = BuildDiagnosticReport(store, ResolveEntry(store, target).key);
        if (human) {
            Write(stdout, report.markdown);
            return 0;
        }
        result = writer.Object();
        writer.AddString(result, "title", report.title);
        writer.AddString(result, "markdown", report.markdown);
    } else if (command == "settings") {
        const auto action = require(), target = require();
        if (action != "get" && action != "set") throw std::invalid_argument("settings requires get or set");
        GameSettings changes;
        std::vector<std::string> unset;
        std::set<std::string, std::less<>> touched;
        if (action == "get")
            end();
        else {
            while (index < args.size()) {
                const auto text = require();
                if (text == "--unset") {
                    const std::string key(require());
                    static_cast<void>(CliGameSetting(key));
                    if (!touched.insert(key).second) throw std::invalid_argument("duplicate settings key: " + key);
                    unset.push_back(key);
                } else {
                    const auto equals = text.find('=');
                    if (equals == std::string_view::npos)
                        throw std::invalid_argument("settings set requires key=value or --unset key");
                    const std::string key(text.substr(0, equals));
                    if (!touched.insert(key).second) throw std::invalid_argument("duplicate settings key: " + key);
                    changes.values.emplace(key, ParseValue(key, text.substr(equals + 1)));
                }
            }
            if (touched.empty()) throw std::invalid_argument("settings set requires at least one change");
        }
        const auto entry = ResolveEntry(store, target);
        const auto& id = entry.key;
        if (entry.Damaged())
            throw LibraryError(LibraryErrorCode::corrupt_config,
                               "damaged library entry; restore it before changing settings");
        const auto saved =
            action == "set" ? PatchGameSettings(store, id, changes, unset) : LoadGameSettings(entry.directory);
        result = SettingsJson(writer, saved, LoadLibraryConfig(store.Root()), entry);
    } else if (command == "run") {
        const auto id = ResolveEntry(store, require()).key;
        LaunchMode mode = LaunchMode::normal;
        std::optional<std::string> backend;
        bool mode_set = false;
        while (index < args.size()) {
            const auto option = require();
            if (option == "--angle-backend" && !backend) {
                backend = require();
                continue;
            }
            if (option != "--mode" || mode_set)
                throw std::invalid_argument("unknown or repeated library run option: " + std::string(option));
            mode_set = true;
            const auto value = require();
            if (value == "preflight")
                mode = LaunchMode::preflight;
            else if (value == "diagnostic")
                mode = LaunchMode::diagnostic;
            else if (value != "normal")
                throw std::invalid_argument("unknown launch mode");
        }
        end();
        auto resolved = ResolveLaunch(store, id, mode);
        if (backend) resolved.options.angle_backend = std::move(backend);
        LogConfig logging;
        logging.status_to_stderr = true;
        logging.file = resolved.options.apk_path.parent_path().parent_path() / "run" / "last-run.log";
        // A game that runs already holds these files; RunGame refuses it below.
        if (resolved.options.run_report && !store.IsRunning(id) &&
            !RotateRunLogs(logging.file->parent_path(),
                           std::get<std::uint32_t>(Setting(LoadLibraryConfig(store.Root()), "log_retention"))))
            Write(stderr, "warning: earlier run logs could not be kept\n");
        const auto code = RunGame(std::move(resolved.options), logging);
        if (code != 0) throw std::runtime_error("library run failed; inspect the runtime log");
        result = writer.Object();
        writer.AddString(result, "installation_id", id);
        writer.AddInteger(result, "exit_code", code);
    } else
        throw std::invalid_argument("unknown library command: " + std::string(command));
    Write(stdout, writer.Serialize(result, human) + "\n");
    return 0;
}
}  // namespace ogplay::cli
