#include "ogplay/hal/fs.h"
#include "ogplay/hal/clock.h"
#include "ogplay/core/logger.h"

#include <windows.h>

namespace ogplay::hal {
std::error_code ReplaceHostFileAtomic(const std::filesystem::path& temporary,
                                      const std::filesystem::path& destination) {
    constexpr unsigned kAttempts = 5;
    DWORD error{};
    unsigned retries{};
    for (unsigned attempt = 0; attempt < kAttempts; ++attempt) {
        // MoveFileEx(REPLACE_EXISTING), used by std::filesystem::rename,
        // cannot replace an open target even with FILE_SHARE_DELETE.
        // ReplaceFile preserves existing readers' file objects instead.
        if (ReplaceFileW(destination.c_str(), temporary.c_str(), nullptr, 0, nullptr, nullptr)) {
            error = ERROR_SUCCESS;
            break;
        }
        error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
            // Creating a new name: do not overwrite a target that races this
            // attempt, and never permit a non-atomic copy across volumes.
            if (MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
                error = ERROR_SUCCESS;
                break;
            }
            error = GetLastError();
        }
        const auto attributes = GetFileAttributesW(destination.c_str());
        const bool readonly = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY);
        const bool transient = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION ||
                               error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS ||
                               (error == ERROR_ACCESS_DENIED && !readonly);
        if (!transient || attempt + 1 == kAttempts) break;
        ++retries;
        SleepPreciseNs(10'000'000ULL << attempt);  // At most 150 ms total backoff.
    }
    if (retries || error) {
        static core::Logger logger;
        static const bool sink = [] {
            logger.AddSink(std::make_shared<core::ConsoleSink>());
            return true;
        }();
        const auto path = destination.u8string();
        logger.Write(error ? core::LogLevel::error : core::LogLevel::warn, "hal.fs.replace",
                     error ? "atomic replacement failed" : "atomic replacement recovered after contention", {},
                     {{"host", std::string(path.begin(), path.end())},
                      {"win32_error", static_cast<std::uint64_t>(error)},
                      {"retries", static_cast<std::uint64_t>(retries)}},
                     {.mode = core::RateLimitMode::none});
    }
    return {static_cast<int>(error), std::system_category()};
}
}  // namespace ogplay::hal
