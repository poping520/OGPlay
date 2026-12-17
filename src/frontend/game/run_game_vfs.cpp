// Guest filesystem assembly: Android standard paths and per-installation saves.

#include "run_game_vfs.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_set>
#include <array>
#include <charconv>
#include <stdexcept>
#include <system_error>
#include <string_view>
#include <vector>

#include "ogplay/base/encoding.h"
#include "ogplay/base/json.h"
#include "ogplay/frontend/user_data_dir.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/hal/fs.h"
#include "ogplay/runtime/integration/dexvm_android.h"

namespace ogplay::frontend {
namespace {

std::string PathUtf8(const std::filesystem::path& path) {
    const auto text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

constexpr base::RateLimitPolicy kUnrestrictedLog{.mode = base::RateLimitMode::none};

[[nodiscard]] std::array<std::byte, 8> AndroidIdEntropy() {
    std::array<std::byte, 8> entropy{};
    hal::FillSecureRandom(entropy);
    return entropy;
}

[[nodiscard]] bool IsInstallationIdForPackage(const std::string_view installation_id, const std::string_view package) {
    if (installation_id == package) return true;
    if (!installation_id.starts_with(package) || installation_id.size() <= package.size() + 1U ||
        installation_id[package.size()] != '-') {
        return false;
    }
    const auto suffix = installation_id.substr(package.size() + 1U);
    if (suffix.front() == '0') return false;
    std::uint32_t number{};
    const auto parsed = std::from_chars(suffix.data(), suffix.data() + suffix.size(), number);
    return parsed.ec == std::errc{} && parsed.ptr == suffix.data() + suffix.size() && number >= 2U;
}

}  // namespace

std::function<std::vector<std::byte>(std::string_view)>
MountApi19SystemPayload(runtime::VirtualFileSystem& filesystem, const std::filesystem::path& payload_root,
                        bool google_play) {
    const auto open = [&](std::string_view relative) {
        const auto path = payload_root / relative;
        try {
            auto file = hal::OpenHostReadFile(path);
            if (file->Info().size == 0) throw std::runtime_error("empty API 19 system payload file: " + PathUtf8(path));
            return file;
        } catch (const std::system_error& error) {
            throw std::runtime_error("cannot open API 19 system payload file " + PathUtf8(path) + ": " + error.what());
        }
    };
    constexpr std::string_view manifest_name = "manifest.json";
    const auto manifest_path = PathUtf8(payload_root / manifest_name);
    const auto manifest = open(manifest_name);
    if (manifest->Info().size > base::JsonDocument::kDefaultMaximumBytes)
        throw std::runtime_error("API 19 system payload manifest is too large: " + manifest_path);
    const auto mapping = manifest->Map();
    const std::string_view json(reinterpret_cast<const char*>(mapping.bytes.data()), mapping.bytes.size());
    base::JsonParseError error;
    const auto document = base::JsonDocument::ParseStrict(json, error);
    if (!document)
        throw std::runtime_error("invalid API 19 system payload manifest " + manifest_path + ": " + error.message);

    struct SystemFile {
        std::string relative;
        std::string guest;
        std::shared_ptr<const hal::HostReadFile> backing{};
    };

    std::vector<SystemFile> files{
        {"framework/" + std::string(runtime::kBootClasspathJar),
         "/system/framework/" + std::string(runtime::kBootClasspathJar)},
        {"framework/framework-res.apk", "/system/framework/framework-res.apk"},
        {"icu/icudt51l.dat", "/system/usr/icu/icudt51l.dat"},
        {"zoneinfo/tzdata", "/system/usr/share/zoneinfo/tzdata"},
    };
    if (google_play) files.push_back({"priv-app/PrebuiltGmsCore.apk", "/system/priv-app/PrebuiltGmsCore.apk"});
    constexpr std::string_view font_prefix = "/system/fonts/";
    std::map<std::string, std::shared_ptr<const hal::HostReadFile>, std::less<>> fonts;
    const auto add_fonts = [&](const base::JsonValue entries) {
        if (!entries.IsArray() || entries.Size() == 0)
            throw std::runtime_error("missing font list in " + manifest_path);
        for (std::size_t i = 0; i < entries.Size(); ++i) {
            const auto path = entries.Element(i)->Member("path").value_or(base::JsonValue{}).String().value_or("");
            const auto name = path.starts_with("fonts/") ? path.substr(6) : std::string_view{};
            if (!name.ends_with(".ttf") || name.find_first_of("/\\:") != std::string_view::npos ||
                name.find('\0') != std::string_view::npos) {
                throw std::runtime_error("invalid font path in " + manifest_path + ": " + std::string(path));
            }
            if (fonts.try_emplace(std::string(name)).second)
                files.push_back({std::string(path), std::string(font_prefix) + std::string(name)});
        }
    };
    const auto root = document->Root();
    add_fonts(root.Member("system_fonts").value_or(base::JsonValue{}));
    add_fonts(root.Member("ui_fallback_font").value_or(base::JsonValue{}).Member("fonts").value_or(base::JsonValue{}));

    for (auto& file : files)
        file.backing = open(file.relative);
    for (const auto& [relative, guest, file] : files) {
        filesystem.PutReadOnlyFile(guest, file->Info().size,
                                   [file](std::uint64_t offset, std::span<std::byte> destination,
                                          std::stop_token stop) { return file->ReadAt(offset, destination, stop); });
        if (guest.starts_with(font_prefix)) fonts.at(guest.substr(font_prefix.size())) = file;
    }

    return [fonts = std::move(fonts), payload_root](std::string_view name) {
        const auto font = fonts.find(name);
        if (font == fonts.end())
            throw std::runtime_error("font is absent from the API 19 system payload: " + std::string(name));
        const auto& file = font->second;
        std::vector<std::byte> bytes(static_cast<std::size_t>(file->Info().size));
        if (file->ReadAt(0, bytes) != bytes.size())
            throw std::runtime_error("API 19 font was truncated: " + PathUtf8(payload_root / "fonts" / name));
        return bytes;
    };
}

void SandboxSession::RemoveTemporaryRoot::operator()(std::filesystem::path* path) const noexcept {
    const std::unique_ptr<std::filesystem::path> owned(path);
    std::error_code error;
    std::filesystem::remove_all(*owned, error);
}

std::string SandboxSession::Describe() const {
    if (temporary_root) return "ephemeral";
    return PathUtf8(root) + " used=" + std::to_string(store->UsedBytes()) + "/" + std::to_string(store->QuotaBytes());
}

RunEnd ClassifyRunEnd(const RunApkExitState& state, const bool fault) noexcept {
    if (state.guest_exit && !state.host_requested) {
        if (state.termination_signal || state.native_exit_code.value_or(state.java_exit_code.value_or(0)) != 0)
            return RunEnd::crashed;
        return state.presented == 0 ? RunEnd::no_frame : RunEnd::exited;
    }
    if (fault) return RunEnd::fault;
    return state.presented == 0 ? RunEnd::no_frame : RunEnd::closed;
}

std::string_view RunEndName(const RunEnd end) noexcept {
    switch (end) {
    case RunEnd::fault: return "fault";
    case RunEnd::crashed: return "crashed";
    case RunEnd::no_frame: return "no_frame";
    case RunEnd::closed: return "closed";
    case RunEnd::exited: return "exited";
    case RunEnd::startup_failed: break;
    }
    return "startup_failed";
}

struct MissingDataRecorder::State final {
    static constexpr std::size_t kLimit = 512;
    // Only counted against what a remount would explain, which kLimit bounds.
    static constexpr std::size_t kFoundLimit = 2048;
    std::mutex mutex;
    std::vector<std::string> paths;  // first-seen order
    std::unordered_set<std::string> seen;
    bool truncated{};
    std::string mount_prefix;  // canonical external mount plus '/', empty without one
    std::vector<std::string> found;
    std::unordered_set<std::string> found_seen;

    void Record(const std::string_view path, const bool hit) {
        if (hit) {
            if (mount_prefix.empty() || path.size() <= mount_prefix.size() || !path.starts_with(mount_prefix)) return;
            std::scoped_lock lock(mutex);
            if (found.size() == kFoundLimit || !found_seen.emplace(path).second) return;
            found.emplace_back(path);
            return;
        }
        if (path != "/sdcard" && !path.starts_with("/sdcard/")) return;
        std::scoped_lock lock(mutex);
        if (seen.contains(std::string(path))) return;
        if (paths.size() == kLimit) {
            truncated = true;
            return;
        }
        seen.emplace(path);
        paths.emplace_back(path);
    }
};

MissingDataRecorder::MissingDataRecorder(runtime::VirtualFileSystem& filesystem, base::Logger& logger,
                                         std::filesystem::path report,
                                         std::optional<std::filesystem::path> external_directory,
                                         std::string external_guest_directory)
    : filesystem_(filesystem), logger_(logger), state_(std::make_shared<State>()), report_(std::move(report)),
      external_directory_(std::move(external_directory)),
      external_guest_directory_(std::move(external_guest_directory)) {
    // A stale report from an earlier run must never describe this one.
    std::error_code error;
    static_cast<void>(std::filesystem::remove(report_, error));
    if (external_directory_) {
        state_->mount_prefix = filesystem_.CanonicalPath(external_guest_directory_);
        if (state_->mount_prefix.back() != '/') state_->mount_prefix.push_back('/');
    }
    filesystem_.SetLookupObserver(
        [state = state_](const std::string_view path, const bool found) { state->Record(path, found); });
}

MissingDataRecorder::~MissingDataRecorder() {
    Write(RunEnd::startup_failed);
}

void MissingDataRecorder::Write(const RunEnd end) noexcept {
    if (written_) return;
    written_ = true;
    try {
        // Detach first: the existence checks below must not record themselves.
        filesystem_.SetLookupObserver({});
        std::vector<std::string> missing, found;
        bool truncated{};
        {
            std::scoped_lock lock(state_->mutex);
            missing = state_->paths;
            truncated = state_->truncated;
            found = state_->found;
        }
        std::erase_if(missing, [&](const std::string& path) {
            try {
                static_cast<void>(filesystem_.Stat(path));
                return true;
            } catch (const runtime::VfsError&) {
                return false;
            }
        });
        base::JsonWriter writer;
        const auto root = writer.Object();
        writer.AddUnsignedInteger(root, "schema", 2);
        writer.AddString(root, "end", std::string(RunEndName(end)));
        if (external_directory_)
            writer.AddString(root, "external_dir", PathUtf8(*external_directory_));
        else
            writer.AddNull(root, "external_dir");
        writer.AddString(root, "external_guest_dir", external_guest_directory_);
        const auto paths = writer.Array();
        for (const auto& path : missing)
            writer.Append(paths, writer.String(path));
        writer.Add(root, "missing", paths);
        writer.AddBool(root, "truncated", truncated);
        const auto hits = writer.Array();
        for (const auto& path : found)
            writer.Append(hits, writer.String(path));
        writer.Add(root, "found", hits);
        const auto text = writer.Serialize(root);
        if (!report_.parent_path().empty()) std::filesystem::create_directories(report_.parent_path());
        auto temporary = report_;
        temporary += ".tmp";
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.write(text.data(), static_cast<std::streamsize>(text.size()));
            if (!output) throw std::runtime_error("cannot write missing data report");
        }
        std::filesystem::rename(temporary, report_);
        logger_.Write(base::LogLevel::info, "frontend.missing_data", "missing data report written", {},
                      {{"path", PathUtf8(report_)},
                       {"end", std::string(RunEndName(end))},
                       {"missing", static_cast<std::uint64_t>(missing.size())},
                       {"truncated", truncated}},
                      kUnrestrictedLog);
    } catch (const std::exception& error) {
        // A diagnostic report never changes how the game session ends.
        try {
            logger_.Write(base::LogLevel::warn, "frontend.missing_data", error.what(), {},
                          {{"path", PathUtf8(report_)}}, kUnrestrictedLog);
        } catch (...) {
        }
    }
}

void MountExternalDirectory(const std::optional<std::filesystem::path>& directory,
                            runtime::VirtualFileSystem& filesystem, const std::optional<std::string>& guest_directory,
                            const runtime::VfsHostWrites writes) {
    // Android primary-storage names must resolve to the same mounted nodes.
    // Canonicalizing the storage path preserves shared file and save state.
    filesystem.AddPathAlias("/storage/emulated/0", "/sdcard");
    filesystem.AddPathAlias("/mnt/sdcard", "/sdcard");
    if (!directory.has_value()) return;
    const auto guest = guest_directory.value_or("/sdcard");
    if (guest != "/sdcard" && !guest.starts_with("/sdcard/")) {
        throw std::invalid_argument("--external-guest-dir must be within /sdcard");
    }
    filesystem.MountHostDirectory(guest, *directory, writes);
}

std::string ResolveInstallationId(const std::filesystem::path& root, const std::string_view package) {
    std::vector<std::string> matches;
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(root, error), end; !error && iterator != end;
         iterator.increment(error)) {
        if (!iterator->is_directory(error)) continue;
        const auto name = iterator->path().filename().string();
        if (IsInstallationIdForPackage(name, package)) {
            matches.push_back(name);
        }
    }
    if (error) {
        throw std::runtime_error("cannot inspect save sandbox installation ids at " + PathUtf8(root));
    }
    if (matches.empty()) return std::string(package);
    if (matches.size() == 1U) return matches.front();
    std::sort(matches.begin(), matches.end());
    throw std::runtime_error("multiple save sandbox installations exist for package " + std::string(package) +
                             "; pass --installation-id <id>");
}

SandboxSession OpenSandbox(const SandboxOptions& options, const std::string& package) {
    SandboxSession session;
    if (options.ephemeral) {
        const auto entropy = AndroidIdEntropy();
        std::uint64_t instance = 0;
        for (const auto byte : entropy)
            instance = (instance << 8U) | std::to_integer<std::uint64_t>(byte);
        session.installation_id = package + "-2" + std::to_string(instance);
        auto directory = std::make_unique<std::filesystem::path>(std::filesystem::temp_directory_path() /
                                                                 ("ogplay-ephemeral-" + session.installation_id));
        if (!std::filesystem::create_directory(*directory))
            throw std::runtime_error("cannot reserve a temporary save sandbox");
        session.temporary_root.reset(directory.release());
        session.root = *session.temporary_root / "storage";
        session.store = runtime::SandboxStore::Create(session.root, session.installation_id, package);
        session.android_id = session.store->EnsureAndroidId(entropy);
        session.serialno = session.store->EnsureSerialNumber(AndroidIdEntropy());
        return session;
    }
    if (options.installation_id.has_value() && options.installation_id->empty()) {
        throw std::runtime_error("--installation-id requires a non-empty id");
    }
    if (options.directory.has_value()) {
        // An explicit directory is the storage itself.
        session.root = *options.directory;
        session.installation_id = options.installation_id.value_or(package);
    } else {
        // Direct launches share storage with the library instance of the same id.
        const auto instances = DefaultInstancesRoot();
        if (!instances.has_value()) {
            throw std::runtime_error("cannot resolve the user data directory for saves; pass "
                                     "--sandbox-dir <dir> or --ephemeral-sandbox");
        }
        std::error_code root_error;
        std::filesystem::create_directories(*instances, root_error);
        if (root_error) throw std::runtime_error("cannot create the library at " + PathUtf8(*instances));
        session.installation_id =
            options.installation_id.has_value() ? *options.installation_id : ResolveInstallationId(*instances, package);
        session.root = *instances / session.installation_id / "storage";
    }
    try {
        session.store = runtime::SandboxStore::Open(session.root, session.installation_id, package);
        session.android_id = session.store->AndroidId().value_or("");
        if (session.android_id.empty()) {
            session.android_id = session.store->EnsureAndroidId(AndroidIdEntropy());
        }
        session.serialno = session.store->SerialNumber().value_or("");
        if (session.serialno.empty()) session.serialno = session.store->EnsureSerialNumber(AndroidIdEntropy());
    } catch (const runtime::VfsError& error) {
        // The repair action has to be in the message: the user owns this
        // directory and may well have edited it.
        throw std::runtime_error("cannot open the save sandbox at " + PathUtf8(session.root) + ": " + error.what() +
                                 " (back up and clear that directory, or pass "
                                 "--ephemeral-sandbox)");
    }
    return session;
}

void AttachSandbox(const SandboxSession& sandbox, const std::string& package, runtime::VirtualFileSystem& filesystem,
                   base::Logger& logger) {
    const auto writable_roots = std::vector<std::string>{"/data/data/" + package, "/sdcard"};
    if (sandbox.temporary_root) {
        logger.Write(base::LogLevel::info, "frontend.run_apk", "ephemeral sandbox: saves are discarded at exit", {}, {},
                     kUnrestrictedLog);
    }
    filesystem.AttachSandbox(*sandbox.store, writable_roots, !sandbox.temporary_root);
    // Host sandbox diagnostics stay at the storage boundary; the session
    // establishes the platform alias for every frontend.
    const auto native_lib_directory = sandbox.store->Directory() / "data" / "lib";
    std::error_code native_lib_error;
    if (std::filesystem::is_directory(native_lib_directory, native_lib_error)) {
        logger.Write(base::LogLevel::warn, "runtime.native.lib_alias_shadowed",
                     "sandbox native library directory is hidden by the API 19 library alias", {},
                     {{"host_path", PathUtf8(native_lib_directory)}}, kUnrestrictedLog);
    }

    for (const auto& root : sandbox.store->RecreatedSemanticRoots()) {
        logger.Write(base::LogLevel::warn, "frontend.run_apk", "recreated missing save sandbox semantic root", {},
                     {{"installation_id", sandbox.store->InstallationId()},
                      {"root", PathUtf8(sandbox.store->Directory() / root)}},
                     kUnrestrictedLog);
    }
    if (sandbox.store->TemporaryFilesRemoved() != 0) {
        logger.Write(base::LogLevel::warn, "frontend.run_apk",
                     "cleared save sandbox temporaries left by an earlier "
                     "crash",
                     {}, {{"count", sandbox.store->TemporaryFilesRemoved()}}, kUnrestrictedLog);
    }
    logger.Write(base::LogLevel::info, "frontend.run_apk", "save sandbox attached", {},
                 {{"root", PathUtf8(sandbox.root)},
                  {"package", sandbox.store->Package()},
                  {"used_bytes", sandbox.store->UsedBytes()},
                  {"quota_bytes", sandbox.store->QuotaBytes()}},
                 kUnrestrictedLog);
}

}  // namespace ogplay::frontend
