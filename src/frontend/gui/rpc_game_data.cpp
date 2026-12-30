#include "frontend/gui/rpc.h"
#include "frontend/gui/rpc_error.h"
#include "ogplay/app/game_data.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <stdexcept>

namespace ogplay::frontend {
namespace {
// Directories hold thousands of files at times; the page only shows what lies at the top.
constexpr std::size_t kShownItems = 200;

std::string Text(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::filesystem::path Path(std::string_view text) {
    return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

void Fields(app::JsonValue params, std::initializer_list<std::string_view> keys) {
    std::size_t found{};
    for (const auto key : keys)
        if (params.Member(key)) ++found;
    if (found != params.Size()) throw std::invalid_argument("unknown parameter");
}

std::string String(app::JsonValue params, std::string_view key, bool empty_allowed = false) {
    const auto value = params.Member(key);
    const auto text = value ? value->String() : std::nullopt;
    if (!text || (text->empty() && !empty_allowed) || text->find('\0') != std::string_view::npos)
        throw std::invalid_argument(std::string(key) + " requires a string");
    return std::string(*text);
}

bool Flag(app::JsonValue params, std::string_view key) {
    const auto value = params.Member(key);
    if (!value) return false;
    if (!value->Bool()) throw std::invalid_argument(std::string(key) + " requires a boolean");
    return *value->Bool();
}

template <class T>
bool Ready(std::future<T>& value) {
    return value.valid() && value.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

// The user's own time: the file name is all they see of it.
std::string LocalTimestamp() {
    const auto now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[24]{};
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%S", &local);
    return text;
}

void AddItems(app::JsonWriter& writer, app::JsonWriter::Value result, const std::vector<GameDataItem>& items) {
    const auto entries = writer.Array();
    for (std::size_t index = 0; index < std::min(items.size(), kShownItems); ++index) {
        const auto entry = writer.Object();
        writer.AddString(entry, "name", items[index].name);
        writer.AddBool(entry, "directory", items[index].directory);
        writer.AddUnsignedInteger(entry, "files", items[index].files);
        writer.AddUnsignedInteger(entry, "bytes", items[index].bytes);
        writer.Append(entries, entry);
    }
    writer.Add(result, "entries", entries);
    writer.AddUnsignedInteger(result, "entry_count", items.size());
}
}  // namespace

app::JsonWriter::Value GameDataJson(app::JsonWriter& writer, const GameDataCandidate& candidate) {
    const auto result = writer.Object();
    writer.AddString(result, "archive", candidate.archive);
    writer.AddString(result, "root", candidate.root);
    if (candidate.package.empty())
        writer.AddNull(result, "package");
    else
        writer.AddString(result, "package", candidate.package);
    writer.AddUnsignedInteger(result, "files", candidate.files);
    writer.AddUnsignedInteger(result, "bytes", candidate.bytes);
    AddItems(writer, result, candidate.entries);
    writer.AddBool(result, "identity", candidate.android_id || candidate.serialno);
    if (candidate.version_code)
        writer.AddUnsignedInteger(result, "version_code", *candidate.version_code);
    else
        writer.AddNull(result, "version_code");
    return result;
}

// One job at a time: opening a chosen file or folder and importing from it, or exporting and saving.
struct GuiRpcService::GameDataState {
    std::uint64_t serial{};
    std::string job, installation, package, state = "idle", failure;
    std::optional<app::UiMessage> failure_ui;
    std::shared_ptr<GameDataSource> source;
    std::unique_ptr<ImportWorkDirectory> work;  // the exported file until it is saved
    std::filesystem::path exported;
    GameDataExport totals;
    std::shared_ptr<ImportProgress> progress;
    std::future<std::shared_ptr<GameDataSource>> opening;
    std::future<bool> importing;
    std::future<GameDataExport> exporting;
    std::future<std::optional<std::filesystem::path>> saving;
    std::string saved_to;
    bool undo{};

    ~GameDataState() {
        if (progress) progress->cancel_requested = true;
        if (opening.valid()) opening.wait();
        if (importing.valid()) importing.wait();
        if (exporting.valid()) exporting.wait();
        if (saving.valid()) saving.wait();
    }

    bool Working() const { return opening.valid() || importing.valid() || exporting.valid(); }

    void Clean() {
        source.reset();
        work.reset();
        exported.clear();
    }

    void Reserve(std::string key, std::string owner) {
        // Closing the page's dialog leaves a system save panel behind at times; it only owns its own file.
        if (Working() || saving.valid()) throw GuiTextError({"host.error.gameDataBusy"});
        Clean();
        job = std::to_string(++serial);
        installation = std::move(key);
        package = std::move(owner);
        failure.clear();
        failure_ui.reset();
        saved_to.clear();
        totals = {};
        undo = false;
        progress = std::make_shared<ImportProgress>();
    }

    void Fail(const std::exception& error) {
        Clean();
        // A cancel that comes too late loses: the work it raced has then finished without an error.
        if (progress && progress->cancel_requested) {
            state = "cancelled";
            return;
        }
        state = "failed";
        failure = error.what();
        if (const auto* ui = app::FindUiMessage(error)) failure_ui = *ui;
    }

    void Update(const GuiRpcHost& host) {
        try {
            if (Ready(opening)) {
                source = opening.get();
                state = "ready";
            }
            if (Ready(importing)) {
                undo = importing.get();
                state = "imported";
                Clean();
            }
            if (Ready(exporting)) {
                totals = exporting.get();
                saving = host.save(exported);
                state = "saving";
            }
            if (Ready(saving)) {
                const auto path = saving.get();
                state = path ? "saved" : "cancelled";
                if (path) saved_to = Text(*path);
                Clean();
            }
            if (state == "ready" && progress->cancel_requested) {
                Clean();
                state = "cancelled";
            }
        } catch (const std::exception& error) {
            Fail(error);
        }
    }
};

bool GuiRpcService::GameDataBusy() const {
    return game_data_ && (game_data_->importing.valid() || game_data_->exporting.valid());
}

app::ConsoleResponse GuiRpcService::GameDataRequest(std::string_view method, app::JsonValue params) {
    // Schema is checked before polling, IO or host interaction.
    if (method == "library.game_data.open")
        Fields(params, {"installation_id", "path"});
    else if (method == "library.game_data.list")
        Fields(params, {"job", "directory"});
    else if (method == "library.game_data.import")
        Fields(params, {"job", "candidate", "directory", "confirmed", "allow_other_package", "keep_identity"});
    else if (method == "library.game_data.export")
        Fields(params, {"installation_id"});
    else if (method == "library.game_data.undo")
        Fields(params, {"installation_id", "confirmed"});
    else if (method == "library.game_data.poll" || method == "library.game_data.cancel")
        Fields(params, {"job"});
    else
        throw std::invalid_argument("unknown game data method");
    if (!game_data_) game_data_ = std::make_shared<GameDataState>();
    auto& job = *game_data_;
    app::JsonWriter writer;
    const auto root = writer.Object(), result = writer.Object();
    const auto confirmed = [&] {
        if (!Flag(params, "confirmed")) throw std::invalid_argument("replacing game data requires confirmed=true");
    };
    if (method == "library.game_data.open" || method == "library.game_data.export" ||
        method == "library.game_data.undo") {
        const auto key = String(params, "installation_id");
        const auto path = method == "library.game_data.open" ? String(params, "path") : std::string{};
        if (method == "library.game_data.undo") confirmed();
        job.Update(host_);
        if (ImportBusy() || job.Working()) throw GuiTextError({"host.error.gameDataBusy"});
        const auto entries = store_.LoadEntries();
        const auto entry = std::ranges::find(entries, key, &LibraryEntry::key);
        if (entry == entries.end() || !entry->metadata)
            throw LibraryError(LibraryErrorCode::not_found, "installation not found");
        if (store_.IsRunning(key))
            throw LibraryError(LibraryErrorCode::running, "instance_running: game is running",
                               app::UiMessage{"host.error.gameRunning"});
        const auto& package = entry->metadata->package;
        if (method == "library.game_data.undo") {
            UndoGameDataImport(store_, key);
            writer.AddString(result, "installation_id", key);
            writer.AddBool(result, "undone", true);
            writer.Add(root, "result", result);
            return {true, writer.Serialize(root)};
        }
        if (method == "library.game_data.open") {
            const auto picked = Path(path);
            // A picked directory handle is opened here: its host may only allow that on this thread.
            std::shared_ptr<ImportSource> tree = host_.open_tree ? host_.open_tree(picked) : nullptr;
            job.Reserve(key, package);
            job.opening = std::async(std::launch::async, [picked, package, tree = std::move(tree),
                                                          library = store_.Root(), progress = job.progress] {
                return std::shared_ptr<GameDataSource>(
                    GameDataSource::Open(picked, package, library, progress.get(), tree));
            });
            job.state = "opening";
        } else {
            if (!host_.save || !host_.timestamp) throw GuiTextError({"host.error.noPicker"});
            job.Reserve(key, package);
            job.work = std::make_unique<ImportWorkDirectory>(store_.Root());
            job.exported = job.work->Path() / Path(GameDataExportName(package, LocalTimestamp()));
            job.exporting =
                std::async(std::launch::async, [store = store_, key, file = job.exported, timestamp = host_.timestamp(),
                                                progress = job.progress]() mutable {
                    return ExportGameData(store, key, file, timestamp, progress.get());
                });
            job.state = "exporting";
        }
    } else {
        if (job.job.empty() || String(params, "job") != job.job) throw std::invalid_argument("unknown or expired job");
        job.Update(host_);
        if (method == "library.game_data.cancel") {
            job.progress->cancel_requested = true;
            job.Update(host_);
        } else if (method == "library.game_data.list") {
            if (job.state != "ready") throw GuiTextError({"host.error.notReady"});
            const auto directory = String(params, "directory", true);
            const auto items = job.source->List(directory);
            if (!items) throw std::invalid_argument("unknown directory");
            writer.AddString(result, "directory", directory);
            // An empty directory can be walked through but not imported.
            const bool any = std::ranges::any_of(*items, [](const auto& item) { return item.files != 0; });
            if (any)
                writer.Add(result, "candidate", GameDataJson(writer, job.source->At(directory)));
            else
                writer.AddNull(result, "candidate");
            AddItems(writer, result, *items);
            writer.Add(root, "result", result);
            return {true, writer.Serialize(root)};
        } else if (method == "library.game_data.import") {
            if (job.state != "ready") throw GuiTextError({"host.error.notReady"});
            confirmed();
            const bool other = Flag(params, "allow_other_package"), keep_identity = Flag(params, "keep_identity");
            const auto index = params.Member("candidate");
            if (index.has_value() == params.Member("directory").has_value())
                throw std::invalid_argument("either candidate or directory is required");
            GameDataCandidate chosen;
            if (index) {
                const auto number = index->UnsignedInteger();
                if (!number || *number >= job.source->Candidates().size())
                    throw std::invalid_argument("unknown candidate");
                chosen = job.source->Candidates()[static_cast<std::size_t>(*number)];
            } else {
                chosen = job.source->At(String(params, "directory", true));
            }
            if (ImportBusy()) throw GuiTextError({"host.error.gameDataBusy"});
            job.importing = std::async(std::launch::async, [store = store_, key = job.installation,
                                                            package = job.package, source = job.source, chosen, other,
                                                            keep_identity, progress = job.progress]() mutable {
                StagedGameData staged(store.Root(), package, *source, chosen, other, progress.get());
                return ImportGameData(store, key, std::move(staged), !keep_identity);
            });
            job.state = "importing";
        }
    }
    writer.AddString(result, "job", job.job);
    writer.AddString(result, "installation_id", job.installation);
    writer.AddString(result, "state", job.state);
    if (job.state == "failed")
        writer.Add(result, "failure", UiTextJson(writer, job.failure, job.failure_ui ? &*job.failure_ui : nullptr));
    if (job.state == "importing" || job.state == "exporting") {
        const auto progress = writer.Object();
        writer.AddUnsignedInteger(progress, "copied_bytes", job.progress->copied_bytes.load(std::memory_order_relaxed));
        writer.AddUnsignedInteger(progress, "total_bytes", job.progress->total_bytes.load(std::memory_order_relaxed));
        writer.Add(result, "progress", progress);
    }
    if (job.state == "ready") {
        const auto candidates = writer.Array();
        for (const auto& candidate : job.source->Candidates())
            writer.Append(candidates, GameDataJson(writer, candidate));
        writer.Add(result, "candidates", candidates);
        writer.AddUnsignedInteger(result, "skipped", job.source->Skipped());
    }
    if (job.state == "imported") writer.AddBool(result, "undo", job.undo);
    if (job.state == "saved") {
        writer.AddString(result, "path", job.saved_to);
        writer.AddUnsignedInteger(result, "files", job.totals.files);
        writer.AddUnsignedInteger(result, "bytes", job.totals.bytes);
    }
    writer.Add(root, "result", result);
    return {true, writer.Serialize(root)};
}
}  // namespace ogplay::frontend
