#include "ogplay/app/game_data.h"

#include "archive_source.h"
#include "external_data.h"
#include "game_data.h"
#include "locks.h"
#include "ogplay/hal/fs.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <system_error>
#include <tuple>
#include <utility>

namespace ogplay::app {
namespace {

constexpr std::string_view kBackup = "data-backup", kPending = "data-backup.pending", kIdentity = "identity.toml";
constexpr std::uint64_t kMaximumManifestBytes = 64U << 10U;

[[nodiscard]] std::vector<std::string_view> Split(std::string_view path) {
    std::vector<std::string_view> parts;
    for (std::size_t start = 0; start < path.size();) {
        const auto end = std::min(path.find('/', start), path.size());
        parts.push_back(path.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

[[nodiscard]] std::string Fold(std::string_view text) {
    std::string folded(text);
    for (auto& character : folded)
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    return folded;
}

[[nodiscard]] std::string_view Name(std::string_view path) {
    const auto slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// The part of path below directory ("" is the source's top); nullopt when it lies elsewhere or is the directory.
[[nodiscard]] std::optional<std::string_view> Below(std::string_view path, std::string_view directory) {
    if (directory.empty()) return path.empty() ? std::nullopt : std::optional(path);
    if (path.size() <= directory.size() + 1 || !path.starts_with(directory) || path[directory.size()] != '/')
        return std::nullopt;
    return path.substr(directory.size() + 1);
}

[[nodiscard]] bool PackageName(std::string_view name) {
    if (name.find('.') == std::string_view::npos || name.front() == '.' || name.back() == '.') return false;
    return std::ranges::all_of(
        name, [](unsigned char character) { return std::isalnum(character) || character == '_' || character == '.'; });
}

// Directories only an app's private directory has. files/ and cache/ are not among them: Android/data has both.
[[nodiscard]] bool PrivateDirectory(std::string_view name) {
    return name == "shared_prefs" || name == "databases" || name.starts_with("app_");
}

// Files a desktop system leaves in every folder and archive it touches.
[[nodiscard]] bool HostLitter(std::string_view path) {
    return path == "__MACOSX" || path.starts_with("__MACOSX/") || Name(path) == ".DS_Store";
}

// lib/ is the installer's link to the native libraries, not the game's data.
[[nodiscard]] bool Imported(std::string_view below) {
    return below != "lib" && !below.starts_with("lib/") && !below.ends_with(".__ogplay_tmp__");
}

struct Manifest final {
    std::string package;
    std::optional<std::string> android_id, serialno;
    std::optional<std::uint32_t> version_code;
    bool escaped_names{};
};

// The flat subset both ogplay-data.toml and a storage directory's identity.toml are written in.
[[nodiscard]] std::optional<Manifest> ParseManifest(const std::string& text) {
    std::map<std::string, std::string, std::less<>> values;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const auto equals = line.find(" = ");
        if (equals == std::string::npos) return std::nullopt;
        auto value = line.substr(equals + 3);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
        values.emplace(line.substr(0, equals), std::move(value));
    }
    const auto number = [&](std::string_view key) -> std::optional<std::uint32_t> {
        const auto found = values.find(key);
        if (found == values.end()) return std::nullopt;
        std::uint32_t value{};
        const auto* end = found->second.data() + found->second.size();
        const auto parsed = std::from_chars(found->second.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end ? std::optional(value) : std::nullopt;
    };
    const auto identity = [&](std::string_view key) -> std::optional<std::string> {
        const auto found = values.find(key);
        if (found == values.end() || found->second.size() != 16 ||
            found->second.find_first_not_of("0123456789abcdef") != std::string::npos)
            return std::nullopt;
        return found->second;
    };
    const auto schema = number("schema");
    if (!schema || !values.contains("package")) return std::nullopt;
    if (*schema != 1)
        throw LibraryError(LibraryErrorCode::invalid_argument, "this game data was exported by a newer OGPlay",
                           UiMessage{"host.error.gameDataNewer"});
    Manifest manifest;
    manifest.package = values["package"];
    if (!PackageName(manifest.package)) return std::nullopt;
    manifest.android_id = identity("android_id");
    manifest.serialno = identity("serialno");
    manifest.version_code = number("version_code");
    return manifest;
}

[[nodiscard]] std::string ReadText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream text;
    text << input.rdbuf();
    if (!input) throw LibraryError(LibraryErrorCode::io_error, "cannot read a library file", path);
    return std::move(text).str();
}

void RemoveTree(const std::filesystem::path& path) {
    std::error_code error;
    static_cast<void>(std::filesystem::remove_all(path, error));
    if (error) throw std::filesystem::filesystem_error("remove_all", path, error);
}

// A source and the directories in it that qualify, before nested backups are looked at.
struct Scan final {
    std::shared_ptr<ImportSource> source;
    std::string archive;
    std::vector<GameDataCandidate> candidates;
};

[[nodiscard]] std::vector<GameDataItem> ListDirectory(const ImportSource& source, std::string_view directory) {
    std::map<std::string, GameDataItem, std::less<>> items;
    const auto add = [&](const std::string& path, bool is_directory, std::uint64_t bytes) {
        const auto below = Below(path, directory);
        if (!below || HostLitter(path)) return;
        const auto slash = below->find('/');
        const std::string name(below->substr(0, slash));
        auto& item = items[name];
        item.name = name;
        item.directory = item.directory || is_directory || slash != std::string_view::npos;
        if (is_directory) return;
        ++item.files;
        item.bytes += bytes;
    };
    for (const auto& file : source.Files())
        add(file.path, false, file.size);
    for (const auto& path : source.Directories())
        add(path, true, 0);
    std::vector<GameDataItem> result;
    for (auto& [name, item] : items)
        result.push_back(std::move(item));
    std::ranges::stable_sort(result,
                             [](const auto& left, const auto& right) { return left.directory > right.directory; });
    return result;
}

[[nodiscard]] GameDataCandidate Describe(const Scan& scan, std::string_view root) {
    GameDataCandidate candidate;
    candidate.archive = scan.archive;
    candidate.root = std::string(root);
    for (auto& item : ListDirectory(*scan.source, root)) {
        if (!Imported(item.name)) continue;
        candidate.files += item.files;
        candidate.bytes += item.bytes;
        candidate.entries.push_back(std::move(item));
    }
    return candidate;
}

// Every directory of the source that qualifies on its own, strongest evidence first.
void FindCandidates(Scan& scan, const std::filesystem::path& work) {
    // Every directory with the names directly in it.
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> children;
    children[""];
    const auto add = [&](std::string_view path, bool is_directory) {
        if (HostLitter(path)) return;
        std::string parent;
        for (const auto part : Split(path)) {
            children[parent].emplace(part);
            parent = parent.empty() ? std::string(part) : parent + "/" + std::string(part);
            if (parent.size() < path.size() || is_directory) children[parent];
        }
    };
    for (const auto& file : scan.source->Files())
        add(file.path, false);
    for (const auto& path : scan.source->Directories())
        add(path, true);
    const auto private_directory = [&](const std::string& directory) {
        const auto found = children.find(directory);
        return found != children.end() && std::ranges::any_of(found->second, [&](const auto& name) {
                   return PrivateDirectory(name) &&
                          children.contains(directory.empty() ? name : directory + "/" + name);
               });
    };
    const auto manifest = [&](const std::string& path) -> std::optional<Manifest> {
        const auto& files = scan.source->Files();
        for (std::size_t index = 0; index < files.size(); ++index) {
            if (files[index].path != path || files[index].size > kMaximumManifestBytes) continue;
            const ImportExtraction extraction{index, work / "manifest"};
            std::error_code error;
            static_cast<void>(std::filesystem::remove(extraction.destination, error));
            scan.source->Extract(std::span(&extraction, 1), nullptr);
            return ParseManifest(ReadText(extraction.destination));
        }
        return std::nullopt;
    };
    const auto propose = [&](const std::string& root, std::string_view package, const std::optional<Manifest>& facts) {
        if (std::ranges::any_of(scan.candidates, [&](const auto& item) { return item.root == root; })) return;
        auto candidate = Describe(scan, root);
        if (candidate.files == 0) return;
        candidate.package = std::string(package);
        if (facts) {
            candidate.android_id = facts->android_id;
            candidate.serialno = facts->serialno;
            candidate.version_code = facts->version_code;
            candidate.escaped_names = true;
        }
        scan.candidates.push_back(std::move(candidate));
    };
    // data/data/<package> and data/user/<n>/<package>, at any depth; beside data/, OGPlay's manifest.
    for (const auto& [directory, names] : children) {
        const auto parts = Split(directory);
        const auto size = parts.size();
        std::size_t depth = 0;
        if (size >= 3 && PackageName(parts[size - 1])) {
            if (parts[size - 2] == "data" && parts[size - 3] == "data")
                depth = 3;
            else if (size >= 4 && parts[size - 3] == "user" && parts[size - 4] == "data" &&
                     std::ranges::all_of(parts[size - 2], [](unsigned char digit) { return std::isdigit(digit); }))
                depth = 4;
        }
        if (depth == 0) continue;
        std::string prefix;
        for (std::size_t index = 0; index + depth < size; ++index)
            prefix.append(parts[index]).push_back('/');
        auto facts = depth == 3 ? manifest(prefix + std::string(kGameDataManifest)) : std::nullopt;
        if (facts && facts->package != parts[size - 1]) facts.reset();
        propose(directory, parts[size - 1], facts);
    }
    // A copy of an instance's own storage directory: identity.toml beside data/.
    for (const auto& [directory, names] : children) {
        const auto prefix = directory.empty() ? std::string{} : directory + "/";
        if (!names.contains(kIdentity) || !children.contains(prefix + "data")) continue;
        if (const auto facts = manifest(prefix + std::string(kIdentity)))
            propose(prefix + "data", facts->package, facts);
    }
    for (const auto& [directory, names] : children) {
        const auto parts = Split(directory);
        if (parts.empty() || !PackageName(parts.back()) || !private_directory(directory)) continue;
        // Shared storage never holds an app's private directory.
        bool shared = false;
        for (std::size_t index = 0; index + 2 < parts.size(); ++index)
            shared = shared || (Fold(parts[index]) == "android" && index + 3 == parts.size());
        if (!shared) propose(directory, parts.back(), std::nullopt);
    }
    if (scan.candidates.empty()) {
        std::string top;
        if (!private_directory(top) && children[top].size() == 1) top = *children[top].begin();
        if (private_directory(top)) propose(top, {}, std::nullopt);
    }
}

[[nodiscard]] std::shared_ptr<ImportSource> OpenFile(const std::filesystem::path& path,
                                                     const ImportProgress* progress) {
    std::array<std::byte, 16> head{};
    try {
        static_cast<void>(hal::OpenHostReadFile(path)->ReadAt(0, head));
    } catch (const std::exception&) {
        throw LibraryError(LibraryErrorCode::not_found, "cannot open the chosen file", UiMessage{"host.error.openFile"},
                           path);
    }
    const std::string_view text(reinterpret_cast<const char*>(head.data()), head.size());
    if (text.starts_with("\x1f\x8b")) return OpenTarGzip(path, progress);
    if (text.starts_with("TB_ARMOR_V1"))
        throw LibraryError(LibraryErrorCode::invalid_argument, "encrypted Titanium Backup files are not supported",
                           UiMessage{"host.error.archiveEncrypted"}, path);
    switch (DetectImportSource(path)) {
    case ImportSourceKind::archive: return OpenArchive(path);
    case ImportSourceKind::apk:
        throw LibraryError(LibraryErrorCode::invalid_argument, "this is an APK, not game data",
                           UiMessage{"host.error.gameDataIsApk"}, path);
    case ImportSourceKind::unknown: break;
    }
    throw LibraryError(LibraryErrorCode::invalid_argument,
                       "unsupported game data format: choose a folder, ZIP, RAR, 7z or .tar.gz",
                       UiMessage{"host.error.gameDataFormat"}, path);
}

[[nodiscard]] bool TarGzipName(std::string_view path) {
    return Fold(path).ends_with(".tar.gz");
}

}  // namespace

struct GameDataSource::Impl final {
    ImportWorkDirectory work;
    std::vector<std::unique_ptr<Scan>> scans;  // the source itself, then its backups
    std::vector<GameDataCandidate> candidates;

    explicit Impl(const std::filesystem::path& library_root) : work(library_root) {}

    [[nodiscard]] const Scan& Of(const GameDataCandidate& candidate) const {
        for (const auto& scan : scans)
            if (scan->archive == candidate.archive) return *scan;
        throw LibraryError(LibraryErrorCode::invalid_argument, "game data is not from this source");
    }

    // The .tar.gz members named for the package; without any, a lone one when nothing else was found.
    void AddBackups(std::string_view package, bool attached, const ImportProgress* progress) {
        const auto& source = *scans.front()->source;
        const auto& files = source.Files();
        std::vector<std::size_t> named, all;
        for (std::size_t index = 0; index < files.size(); ++index) {
            if (!TarGzipName(files[index].path) || HostLitter(files[index].path)) continue;
            all.push_back(index);
            if (Name(files[index].path).starts_with(std::string(package) + "-")) named.push_back(index);
        }
        if (named.empty() && !attached && all.size() == 1 && scans.front()->candidates.empty()) named = all;
        // Titanium Backup names end in the date and time, so the later name is the newer backup.
        std::ranges::sort(named, [&](std::size_t left, std::size_t right) {
            return Name(files[left].path) > Name(files[right].path);
        });
        std::vector<ImportExtraction> work_items;
        for (const auto index : named)
            work_items.push_back({index, work.Path() / ("backup-" + std::to_string(index))});
        auto ordered = work_items;
        std::ranges::sort(ordered, {}, &ImportExtraction::index);
        if (!ordered.empty()) scans.front()->source->Extract(ordered, nullptr);
        for (const auto& item : work_items) {
            auto scan = std::make_unique<Scan>();
            scan->archive = files[item.index].path;
            try {
                scan->source = OpenFile(item.destination, progress);
                FindCandidates(*scan, work.Path());
            } catch (const LibraryError&) {
                // One unreadable backup among others, or beside a game, is passed over.
                if (attached || work_items.size() > 1 || !scans.front()->candidates.empty()) continue;
                throw;
            }
            scans.push_back(std::move(scan));
        }
    }

    void Collect(std::string_view package, bool attached) {
        for (const auto& scan : scans)
            candidates.insert(candidates.end(), scan->candidates.begin(), scan->candidates.end());
        const auto own = [&](const GameDataCandidate& candidate) { return candidate.package == package; };
        // A whole device's backup holds every app: with the wanted one there, the others are noise.
        if (attached || std::ranges::any_of(candidates, own))
            std::erase_if(candidates, [&](const auto& candidate) { return !own(candidate); });
    }
};

GameDataSource::GameDataSource(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

GameDataSource::~GameDataSource() = default;

std::unique_ptr<GameDataSource> GameDataSource::Open(const std::filesystem::path& path, std::string_view package,
                                                     const std::filesystem::path& library_root,
                                                     const ImportProgress* progress,
                                                     std::shared_ptr<ImportSource> tree) {
    auto impl = std::make_unique<Impl>(library_root);
    auto scan = std::make_unique<Scan>();
    std::error_code error;
    if (tree)
        scan->source = std::move(tree);
    else if (std::filesystem::is_directory(path, error))
        scan->source = OpenDataDirectory(path, library_root, true);
    else
        scan->source = OpenFile(path, progress);
    FindCandidates(*scan, impl->work.Path());
    impl->scans.push_back(std::move(scan));
    impl->AddBackups(package, false, progress);
    impl->Collect(package, false);
    if (impl->scans.front()->source->Files().empty())
        throw LibraryError(LibraryErrorCode::invalid_argument, "the chosen game data is empty",
                           UiMessage{"host.error.gameDataEmpty"}, path);
    return std::unique_ptr<GameDataSource>(new GameDataSource(std::move(impl)));
}

std::unique_ptr<GameDataSource> GameDataSource::FindAttached(std::shared_ptr<ImportSource> source,
                                                             std::string_view package,
                                                             const std::filesystem::path& library_root) {
    auto impl = std::make_unique<Impl>(library_root);
    auto scan = std::make_unique<Scan>();
    scan->source = std::move(source);
    FindCandidates(*scan, impl->work.Path());
    impl->scans.push_back(std::move(scan));
    impl->AddBackups(package, true, nullptr);
    impl->Collect(package, true);
    if (impl->candidates.empty()) return nullptr;
    return std::unique_ptr<GameDataSource>(new GameDataSource(std::move(impl)));
}

const std::vector<GameDataCandidate>& GameDataSource::Candidates() const noexcept {
    return impl_->candidates;
}

std::size_t GameDataSource::Skipped() const {
    std::size_t skipped = 0;
    for (const auto& scan : impl_->scans)
        skipped += scan->source->Skipped();
    return skipped;
}

std::optional<std::vector<GameDataItem>> GameDataSource::List(std::string_view directory) const {
    auto items = ListDirectory(*impl_->scans.front()->source, directory);
    if (!items.empty() || directory.empty()) return items;
    const auto& directories = impl_->scans.front()->source->Directories();
    if (std::ranges::find(directories, directory) == directories.end()) return std::nullopt;
    return items;
}

GameDataCandidate GameDataSource::At(std::string_view directory) const {
    const auto& scan = *impl_->scans.front();
    for (const auto& candidate : scan.candidates)
        if (candidate.root == directory) return candidate;
    auto candidate = Describe(scan, directory);
    if (candidate.files == 0)
        throw LibraryError(LibraryErrorCode::invalid_argument,
                           "no game data in this directory: " + std::string(directory),
                           UiMessage{"host.error.gameDataEmpty"});
    return candidate;
}

bool GameDataSource::Owns(std::string_view path) const {
    if (Name(path) == kGameDataManifest) return true;
    for (const auto& candidate : impl_->candidates) {
        if (candidate.archive.empty()) {
            if (Below(path, candidate.root)) return true;
            continue;
        }
        // <package>-<date>-<time>.tar.gz and its .properties; the backed-up APK is <package>-<md5>.apk.gz.
        if (path == candidate.archive) return true;
        const auto slash = candidate.archive.rfind('/');
        const auto directory =
            slash == std::string::npos ? std::string_view{} : std::string_view(candidate.archive).substr(0, slash);
        const auto below = Below(path, directory);
        if (below && below->find('/') == std::string_view::npos && below->starts_with(candidate.package + "-") &&
            (below->ends_with(".properties") || below->ends_with(".apk.gz") || TarGzipName(*below)))
            return true;
    }
    return false;
}

void ExcludeGameData(ArchivePlan& plan, const std::vector<ImportFile>& files, const GameDataSource& game_data) {
    const auto owned = [&](const ArchiveData& item) { return game_data.Owns(files[item.index].path); };
    std::erase_if(plan.data, owned);
    for (auto& extra : plan.extras) {
        std::erase_if(extra.members, [&](const ArchiveData& item) {
            if (!owned(item)) return false;
            extra.bytes -= files[item.index].size;
            return true;
        });
    }
    std::erase_if(plan.extras, [](const ArchiveExtra& extra) { return extra.members.empty(); });
}

struct StagedGameData::Impl final {
    ImportWorkDirectory work;
    std::string package;
    std::optional<std::string> android_id, serialno;
    std::uint64_t bytes{}, entries{};

    explicit Impl(const std::filesystem::path& library_root) : work(library_root) {}
};

StagedGameData::StagedGameData(const std::filesystem::path& library_root, std::string_view package,
                               GameDataSource& source, const GameDataCandidate& candidate, bool allow_other_package,
                               ImportProgress* progress)
    : impl_(std::make_unique<Impl>(library_root)) {
    if (!allow_other_package && !candidate.package.empty() && candidate.package != package)
        throw LibraryError(LibraryErrorCode::invalid_argument,
                           "this game data belongs to " + candidate.package + ", not " + std::string(package),
                           UiMessage{"host.error.gameDataPackage", {{"package", candidate.package}}});
    impl_->package = std::string(package);
    impl_->android_id = candidate.android_id;
    impl_->serialno = candidate.serialno;
    const auto& scan = source.impl_->Of(candidate);
    const auto storage = impl_->work.Path() / "storage";
    const auto reject = [](std::string_view why, std::string_view path) {
        throw LibraryError(LibraryErrorCode::invalid_argument, std::string(why) + ": " + std::string(path),
                           UiMessage{"host.error.gameDataName", {{"path", std::string(path)}}});
    };
    // Guests see names without regard to ASCII case, so two that differ only in it cannot both be stored.
    std::map<std::string, std::string, std::less<>> directories, names;
    const auto host_path = [&](std::string_view below, bool is_directory) {
        auto host = storage / "data";
        std::string folded, spelled;
        const auto parts = Split(below);
        for (std::size_t index = 0; index < parts.size(); ++index) {
            std::string guest(parts[index]);
            try {
                if (candidate.escaped_names) guest = runtime::SandboxStore::UnescapeSegment(guest);
            } catch (const runtime::VfsError&) {
                reject("invalid storage name", below);
            }
            if (guest.empty() || guest == "." || guest == ".." || guest.find('/') != std::string::npos ||
                guest.find('\0') != std::string::npos)
                reject("unusable name", below);
            const auto escaped = runtime::SandboxStore::EscapeSegment(guest);
            if (escaped.size() > runtime::SandboxStore::MaximumEncodedNameBytes()) reject("name too long", below);
            host /= ImportFilePath(escaped);
            folded.append("/").append(Fold(guest));
            spelled.append("/").append(guest);
            const bool directory = is_directory || index + 1 < parts.size();
            auto& own = directory ? directories : names;
            if ((directory ? names : directories).contains(folded)) reject("name is both a file and a folder", below);
            if (const auto [found, added] = own.emplace(folded, spelled); !added && found->second != spelled)
                reject("names differ only in letter case", below);
        }
        return host;
    };
    try {
        static_cast<void>(runtime::SandboxStore::Create(storage, package, package));
        // An archive may hold a path twice; the later one stands, as when unpacking it.
        std::map<std::filesystem::path, std::size_t> chosen;
        const auto& files = scan.source->Files();
        for (std::size_t index = 0; index < files.size(); ++index)
            if (const auto below = Below(files[index].path, candidate.root);
                below && Imported(*below) && !HostLitter(files[index].path))
                chosen.insert_or_assign(host_path(*below, false), index);
        std::vector<std::filesystem::path> empty_directories;
        for (const auto& path : scan.source->Directories())
            if (const auto below = Below(path, candidate.root); below && Imported(*below) && !HostLitter(path))
                empty_directories.push_back(host_path(*below, true));
        std::vector<ImportExtraction> work;
        for (const auto& [destination, index] : chosen) {
            work.push_back({index, destination});
            impl_->bytes += files[index].size;
        }
        impl_->entries = chosen.size() + directories.size();
        const runtime::SandboxConfig limits;
        if (impl_->bytes > limits.byte_quota || impl_->entries > limits.maximum_files)
            throw LibraryError(LibraryErrorCode::invalid_argument, "the game data exceeds the storage limits",
                               UiMessage{"host.error.gameDataTooLarge"});
        std::ranges::sort(work, {}, &ImportExtraction::index);
        if (progress) progress->total_bytes.fetch_add(impl_->bytes, std::memory_order_relaxed);
        if (!work.empty()) scan.source->Extract(work, progress);
        for (const auto& directory : empty_directories)
            std::filesystem::create_directories(directory);
        // Opening it applies the storage's own checks to what is now on disk.
        static_cast<void>(runtime::SandboxStore::Open(storage, package, package));
        ThrowIfImportCancelled(progress);
    } catch (const LibraryError&) {
        throw;
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot prepare game data: ") + exception.what());
    }
}

StagedGameData::~StagedGameData() = default;
StagedGameData::StagedGameData(StagedGameData&&) noexcept = default;
StagedGameData& StagedGameData::operator=(StagedGameData&&) noexcept = default;

namespace {

// Puts a kept identity.toml back into storage.
void RestoreIdentity(const std::filesystem::path& kept, const std::filesystem::path& storage) {
    if (!std::filesystem::exists(kept)) return;
    auto temporary = storage / kIdentity;
    temporary += ".__ogplay_tmp__";
    std::filesystem::copy_file(kept, temporary, std::filesystem::copy_options::overwrite_existing);
    if (const auto error = hal::ReplaceHostFileAtomic(temporary, storage / kIdentity))
        throw std::filesystem::filesystem_error("rename", temporary, error);
}

struct LockedEntry final {
    hal::FileLock library;
    hal::FileLock running;
    LibraryEntry entry;
};

[[nodiscard]] LockedEntry LockEntry(LibraryStore& store, std::string_view key) {
    auto library = RequireLibraryLock(store.Root());
    auto entries = store.LoadEntries();
    const auto found = std::ranges::find(entries, key, &LibraryEntry::key);
    if (found == entries.end()) throw LibraryError(LibraryErrorCode::not_found, "library entry does not exist");
    if (found->Damaged() || !found->metadata)
        throw LibraryError(LibraryErrorCode::corrupt_config, "damaged library entry cannot change its game data",
                           found->directory);
    auto running = TryRunningLock(store, key);
    if (!running)
        throw LibraryError(LibraryErrorCode::running,
                           "instance_running: game is running; stop it before changing its game data",
                           UiMessage{"host.error.gameRunning"}, found->directory);
    RecoverGameData(found->directory);
    return {std::move(library), std::move(*running), std::move(*found)};
}

}  // namespace

void RecoverGameData(const std::filesystem::path& entry_directory) {
    const auto storage = LibraryStoragePath(entry_directory), backup = entry_directory / kBackup,
               pending = entry_directory / kPending;
    try {
        if (std::filesystem::exists(pending)) {
            // The import did not finish: whatever is in place goes, the data from before comes back.
            if (std::filesystem::exists(pending / "data")) {
                RestoreIdentity(pending / kIdentity, storage);
                RemoveTree(pending / "discard");
                if (std::filesystem::exists(storage / "data"))
                    std::filesystem::rename(storage / "data", pending / "discard");
                std::filesystem::rename(pending / "data", storage / "data");
            }
            RemoveTree(pending);
        }
        if (!std::filesystem::exists(backup)) return;
        // An undo that had already taken the imported data away.
        if (std::filesystem::exists(backup / "data") && !std::filesystem::exists(storage / "data"))
            std::filesystem::rename(backup / "data", storage / "data");
        if (!std::filesystem::exists(backup / "data")) RemoveTree(backup);
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::io_error,
                           std::string("cannot recover the game data of an interrupted import: ") + exception.what(),
                           entry_directory);
    }
}

void DiscardGameDataBackup(const std::filesystem::path& entry_directory) {
    const auto backup = entry_directory / kBackup;
    // Renamed first: a removal cut short must not leave part of the data looking like a backup.
    if (std::filesystem::exists(backup / "data")) {
        RemoveTree(backup / "discard");
        std::filesystem::rename(backup / "data", backup / "discard");
    }
    RemoveTree(backup);
}

bool ImportGameData(LibraryStore& store, std::string_view key, StagedGameData data, bool restore_identity) {
    const auto locked = LockEntry(store, key);
    const auto& directory = locked.entry.directory;
    const auto& package = locked.entry.metadata->package;
    auto& staged = *data.impl_;
    if (staged.package != package)
        throw LibraryError(LibraryErrorCode::invalid_argument, "game data was prepared for another package", directory);
    const auto storage = LibraryStoragePath(directory), backup = directory / kBackup, pending = directory / kPending;
    bool had_data = false;
    try {
        {
            const auto current = runtime::SandboxStore::Open(storage, key, package);
            std::uint64_t bytes = staged.bytes, entries = staged.entries;
            for (const auto& entry : current->Entries()) {
                if (entry.path.starts_with("/sdcard/")) {
                    bytes += entry.size;
                    ++entries;
                } else {
                    had_data = had_data || !entry.is_directory;
                }
            }
            if (bytes > current->QuotaBytes() || entries > current->EntryQuota())
                throw LibraryError(LibraryErrorCode::invalid_argument, "the game data exceeds the storage limits",
                                   UiMessage{"host.error.gameDataTooLarge"}, directory);
        }
        try {
            std::filesystem::create_directory(pending);
            std::filesystem::copy_file(storage / kIdentity, pending / kIdentity);
            std::filesystem::rename(storage / "data", pending / "data");
            std::filesystem::rename(staged.work.Path() / "storage" / "data", storage / "data");
            if (restore_identity && (staged.android_id || staged.serialno))
                runtime::SandboxStore::Open(storage, key, package)->SetIdentity(staged.android_id, staged.serialno);
            DiscardGameDataBackup(directory);
            if (had_data) std::filesystem::rename(pending, backup);
        } catch (...) {
            RecoverGameData(directory);
            throw;
        }
        // Nothing to go back to. Moved aside first, so an interrupted removal cannot be taken for a kept backup.
        if (!had_data) {
            std::filesystem::rename(pending / "data", pending / "discard");
            std::error_code error;
            static_cast<void>(std::filesystem::remove_all(pending, error));
        }
    } catch (const LibraryError&) {
        throw;
    } catch (const std::exception& exception) {
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot import game data: ") + exception.what(),
                           directory);
    }
    return had_data;
}

bool CanUndoGameDataImport(const std::filesystem::path& entry_directory) {
    std::error_code error;
    return std::filesystem::is_directory(entry_directory / kBackup / "data", error);
}

void UndoGameDataImport(LibraryStore& store, std::string_view key) {
    const auto locked = LockEntry(store, key);
    const auto& directory = locked.entry.directory;
    const auto storage = LibraryStoragePath(directory), backup = directory / kBackup;
    if (!CanUndoGameDataImport(directory))
        throw LibraryError(LibraryErrorCode::not_found, "there is no game data import to undo",
                           UiMessage{"host.error.gameDataNoUndo"}, directory);
    try {
        RestoreIdentity(backup / kIdentity, storage);
        RemoveTree(backup / "discard");
        if (std::filesystem::exists(storage / "data")) std::filesystem::rename(storage / "data", backup / "discard");
        std::filesystem::rename(backup / "data", storage / "data");
    } catch (const std::exception& exception) {
        RecoverGameData(directory);
        throw LibraryError(LibraryErrorCode::io_error, std::string("cannot undo the import: ") + exception.what(),
                           directory);
    }
    // The old data is back; leftovers are swept by the next recovery.
    std::error_code error;
    static_cast<void>(std::filesystem::remove_all(backup, error));
}

}  // namespace ogplay::app
