#pragma once

// Guest filesystem assembly for Android standard storage paths.
// Kept apart from the session loop so both stay readable.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ogplay/core/logger.h"
#include "ogplay/frontend/run_apk_progress.h"
#include "ogplay/loader/apk.h"
#include "ogplay/runtime/vfs/sandbox_store.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::frontend {

// Mount API 19 system data with positioned reads. The returned Skia font source
// shares the opened font files with the guest VFS.
std::function<std::vector<std::byte>(std::string_view)>
MountApi19SystemPayload(runtime::VirtualFileSystem& filesystem, const std::filesystem::path& payload_root);

struct SandboxOptions final {
    // The storage directory itself; otherwise <user data>/library/<id>/storage,
    // shared with the library instance of that id.
    std::optional<std::filesystem::path> directory;
    // Automation and debugging: run with no persistence at all.
    bool ephemeral{};
    // Advanced override selected by the library. Direct APK launches resolve
    // a unique existing instance or allocate the package-named first instance.
    std::optional<std::string> installation_id;
};

struct SandboxSession final {
    struct RemoveTemporaryRoot {
        void operator()(std::filesystem::path* path) const noexcept;
    };

    // Destroy the store before removing its temporary directory.
    std::unique_ptr<std::filesystem::path, RemoveTemporaryRoot> temporary_root;
    // Must outlive the VirtualFileSystem.
    std::unique_ptr<runtime::SandboxStore> store;
    std::filesystem::path root;
    // Exact instance identity propagated to both the sandbox and guest
    // platform facts. Ephemeral sessions use a fresh non-persistent value.
    std::string installation_id;
    // Per-sandbox API 19 identity. Never derived from host hardware.
    std::string android_id;
    // Per-sandbox ro.serialno, independent of android_id.
    std::string serialno;

    [[nodiscard]] std::string Describe() const;
};

// ADR-0146: how a session ended, judged when the run loop stops so a teardown
// error after the user closed a running game does not count. closed and exited
// mean the game ran; every other end is a failed run.
enum class RunEnd { startup_failed, fault, crashed, no_frame, closed, exited };

// The game's own exit wins over a fault, since a native exit unwinds as one.
[[nodiscard]] RunEnd ClassifyRunEnd(const RunApkExitState& state, bool fault) noexcept;
// The report spelling shared by last-run-missing.json and last-run.json.
[[nodiscard]] std::string_view RunEndName(RunEnd end) noexcept;

// ADR-0146: collects /sdcard read lookups that found nothing, and paths found
// under the external mount, while attached and writes them with the mount facts
// and how the run ended. Destruction writes startup_failed, so startup faults
// still leave a report; declare it after (destroy it before) the filesystem.
class MissingDataRecorder final {
public:
    MissingDataRecorder(runtime::VirtualFileSystem& filesystem, core::Logger& logger,
                        std::filesystem::path report,
                        std::optional<std::filesystem::path> external_directory,
                        std::string external_guest_directory);
    ~MissingDataRecorder();
    MissingDataRecorder(const MissingDataRecorder&) = delete;
    MissingDataRecorder& operator=(const MissingDataRecorder&) = delete;
    // Drops paths that exist by now (files the game created itself); idempotent.
    void Write(RunEnd end) noexcept;

private:
    struct State;
    runtime::VirtualFileSystem& filesystem_;
    core::Logger& logger_;
    std::shared_ptr<State> state_;
    std::filesystem::path report_;
    std::optional<std::filesystem::path> external_directory_;
    std::string external_guest_directory_;
    bool written_{};
};

// Mounts external data at /sdcard or an explicitly supplied storage subdirectory.
// The game changes the data directory in place; an ephemeral session passes
// overlay so its changes stay in the discarded sandbox.
void MountExternalDirectory(
    const std::optional<std::filesystem::path>& directory,
    runtime::VirtualFileSystem& filesystem,
    const std::optional<std::string>& guest_directory = std::nullopt,
    runtime::VfsHostWrites writes = runtime::VfsHostWrites::in_place);
// Opens the save sandbox for this package. Persistence never degrades
// silently: either it opens or the launch fails with a fixable message.
[[nodiscard]] SandboxSession OpenSandbox(const SandboxOptions& options, const std::string& package);
// The instance a direct launch uses below root (<user data>/library): the
// only one of package, or the package-named first one when there is none.
[[nodiscard]] std::string ResolveInstallationId(const std::filesystem::path& root, std::string_view package);

// Attaches the overlay after every read-only layer is mounted and reports
// the sandbox facts.
void AttachSandbox(const SandboxSession& sandbox,
                   const std::string& package,
                   runtime::VirtualFileSystem& filesystem,
                   core::Logger& logger);

}  // namespace ogplay::frontend
