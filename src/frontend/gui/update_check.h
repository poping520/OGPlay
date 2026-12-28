#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace ogplay::app {
class Logger;
}

namespace ogplay::frontend {

struct UpdateStatus final {
    std::string current;
    // From the last successful check: the newest release (none when the project has none) and when, in Unix ms.
    std::optional<std::string> latest;
    std::optional<std::int64_t> checked_at;
    bool checking{};
    // This launcher's latest attempt failed (offline, rate limited, ...); the stored result stays.
    bool failed{};
    // latest is a newer version than current.
    bool available{};
};

// True when latest names a newer release than current. Both are dotted numbers with an optional leading v;
// a -suffix or +suffix is ignored, except that a release is newer than its own -pre-release.
// Anything unparsable is never newer.
[[nodiscard]] bool IsNewerVersion(std::string_view latest, std::string_view current);

// Asks GitHub for OGPlay's latest release (api.github.com, host sockets and TLS). Returns its version, none
// when the project has no release; throws when the check fails.
[[nodiscard]] std::optional<std::string> FetchLatestOgplayRelease(const std::function<bool()>& cancelled);

// Checks for a newer OGPlay release on a background thread. Automatic checks run at most once per kIntervalMs;
// a check by hand always runs and, when it succeeds, also counts for that interval. Only a successful check
// counts and is kept in state_file with its result, so a later launcher start still knows about the update.
class UpdateChecker final {
public:
    static constexpr std::int64_t kIntervalMs = 24LL * 60 * 60 * 1000;
    using Fetch = std::function<std::optional<std::string>(const std::function<bool()>& cancelled)>;

    UpdateChecker(std::filesystem::path state_file, std::string current, Fetch fetch,
                  std::function<std::int64_t()> now, app::Logger* logger = nullptr);
    ~UpdateChecker();
    UpdateChecker(const UpdateChecker&) = delete;
    UpdateChecker& operator=(const UpdateChecker&) = delete;

    // Starts a check unless one is running or, for an automatic one, the last successful check is under
    // kIntervalMs old (a clock set back before it does not hold it off). True when a check started.
    bool Check(bool manual = false);
    [[nodiscard]] UpdateStatus Status() const;
    // Blocks until a running check ends.
    void Wait();

private:
    void Run();
    void Save(const std::optional<std::string>& latest, std::int64_t checked_at) const;

    std::filesystem::path state_file_;
    std::string current_;
    Fetch fetch_;
    std::function<std::int64_t()> now_;
    app::Logger* logger_;
    mutable std::mutex mutex_;
    std::optional<std::string> latest_;
    std::optional<std::int64_t> checked_at_;
    bool checking_{};
    bool failed_{};
    std::atomic<bool> cancel_{};
    std::thread worker_;
};

}  // namespace ogplay::frontend
