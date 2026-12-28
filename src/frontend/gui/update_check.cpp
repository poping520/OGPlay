#include "frontend/gui/update_check.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include "ogplay/app/https.h"
#include "ogplay/app/json.h"
#include "ogplay/app/logging.h"
#include "ogplay/base/version.h"

namespace ogplay::frontend {
namespace {

std::string PathUtf8(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::optional<std::vector<std::uint64_t>> VersionParts(std::string_view text) {
    if (text.starts_with('v') || text.starts_with('V')) text.remove_prefix(1);
    text = text.substr(0, text.find_first_of("-+"));
    std::vector<std::uint64_t> parts;
    while (true) {
        const auto dot = text.find('.');
        const auto part = text.substr(0, dot);
        std::uint64_t value{};
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), value);
        if (part.empty() || error != std::errc{} || end != part.data() + part.size()) return std::nullopt;
        parts.push_back(value);
        if (dot == std::string_view::npos) return parts;
        text.remove_prefix(dot + 1);
    }
}

bool IsPrerelease(std::string_view text) {
    return text.substr(0, text.find('+')).find('-') != std::string_view::npos;
}

}  // namespace

bool IsNewerVersion(std::string_view latest, std::string_view current) {
    auto newer = VersionParts(latest), installed = VersionParts(current);
    if (!newer || !installed) return false;
    const auto size = std::max(newer->size(), installed->size());
    newer->resize(size);
    installed->resize(size);
    if (*newer == *installed) return IsPrerelease(current) && !IsPrerelease(latest);
    return *newer > *installed;
}

std::optional<std::string> FetchLatestOgplayRelease(const std::function<bool()>& cancelled) {
    app::HttpsRequest request;
    request.host = "api.github.com";
    request.target = "/repos/poping520/OGPlay/releases/latest";
    request.headers = {{"User-Agent", "OGPlay/" + std::string(base::Version())},
                       {"Accept", "application/vnd.github+json"},
                       {"X-GitHub-Api-Version", "2022-11-28"}};
    request.cancelled = cancelled;
    const auto response = app::HttpsGet(request);
    // GitHub answers 404 while the project has no published (non-draft, non-prerelease) release.
    if (response.status == 404) return std::nullopt;
    if (response.status != 200) throw std::runtime_error("GitHub answered HTTP " + std::to_string(response.status));
    app::JsonParseError error;
    const auto document = app::JsonDocument::ParseStrict(response.body, error);
    if (!document) throw std::runtime_error("GitHub release is not JSON: " + error.message);
    const auto tag = document->Root().Member("tag_name");
    const auto text = tag ? tag->String() : std::nullopt;
    if (!text || text->empty()) throw std::runtime_error("GitHub release has no tag_name");
    return std::string(*text);
}

UpdateChecker::UpdateChecker(std::filesystem::path state_file, std::string current, Fetch fetch,
                             std::function<std::int64_t()> now, app::Logger* logger)
    : state_file_(std::move(state_file)),
      current_(std::move(current)),
      fetch_(std::move(fetch)),
      now_(std::move(now)),
      logger_(logger) {
    std::ifstream file(state_file_, std::ios::binary);
    if (!file) return;
    std::ostringstream text;
    text << file.rdbuf();
    app::JsonParseError error;
    const auto document = app::JsonDocument::ParseStrict(text.str(), error, 64U * 1024U);
    const auto checked = document ? document->Root().Member("checked_at") : std::nullopt;
    const auto latest = document ? document->Root().Member("latest") : std::nullopt;
    if (!checked || !checked->Integer() || !latest || (!latest->IsNull() && !latest->String())) {
        // A broken record only costs one more check.
        if (logger_)
            logger_->Write(app::LogLevel::warn, "frontend.gui.update", "update check record ignored", {},
                           {{"path", PathUtf8(state_file_)}});
        return;
    }
    checked_at_ = *checked->Integer();
    if (const auto value = latest->String()) latest_ = std::string(*value);
}

UpdateChecker::~UpdateChecker() {
    cancel_ = true;
    if (worker_.joinable()) worker_.join();
}

bool UpdateChecker::Check(bool manual) {
    std::scoped_lock lock(mutex_);
    if (checking_) return false;
    const auto now = now_();
    if (!manual && checked_at_ && now >= *checked_at_ && now - *checked_at_ < kIntervalMs) return false;
    // A finished worker no longer takes the lock, so joining it here cannot block on us.
    if (worker_.joinable()) worker_.join();
    checking_ = true;
    worker_ = std::thread([this] { Run(); });
    return true;
}

UpdateStatus UpdateChecker::Status() const {
    std::scoped_lock lock(mutex_);
    UpdateStatus status;
    status.current = current_;
    status.latest = latest_;
    status.checked_at = checked_at_;
    status.checking = checking_;
    status.failed = failed_;
    status.available = latest_ && IsNewerVersion(*latest_, current_);
    return status;
}

void UpdateChecker::Wait() {
    std::thread worker;
    {
        std::scoped_lock lock(mutex_);
        worker = std::move(worker_);
    }
    if (worker.joinable()) worker.join();
}

void UpdateChecker::Save(const std::optional<std::string>& latest, std::int64_t checked_at) const {
    app::JsonWriter writer;
    const auto root = writer.Object();
    writer.AddInteger(root, "checked_at", checked_at);
    if (latest)
        writer.AddString(root, "latest", *latest);
    else
        writer.AddNull(root, "latest");
    const auto text = writer.Serialize(root);
    auto partial = state_file_;
    partial += ".partial";
    std::filesystem::create_directories(state_file_.parent_path());
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!file) throw std::runtime_error("cannot write the update check record");
    }
    std::filesystem::rename(partial, state_file_);
}

void UpdateChecker::Run() {
    std::optional<std::string> latest;
    std::string failure;
    try {
        latest = fetch_([this] { return cancel_.load(); });
    } catch (const std::exception& error) {
        failure = error.what();
    }
    const auto checked_at = now_();
    if (failure.empty()) {
        try {
            Save(latest, checked_at);
        } catch (const std::exception& error) {
            // Still counts for this launcher; the next start checks again.
            if (logger_)
                logger_->Write(app::LogLevel::warn, "frontend.gui.update", "update check record not saved", {},
                               {{"reason", std::string(error.what())}});
        }
    }
    if (logger_) {
        if (failure.empty())
            logger_->Write(app::LogLevel::info, "frontend.gui.update", "update check finished", {},
                           {{"current", current_}, {"latest", latest.value_or("")}});
        else
            logger_->Write(app::LogLevel::warn, "frontend.gui.update", "update check failed", {},
                           {{"reason", failure}});
    }
    std::scoped_lock lock(mutex_);
    if (failure.empty()) {
        latest_ = std::move(latest);
        checked_at_ = checked_at;
    }
    failed_ = !failure.empty();
    checking_ = false;
}

}  // namespace ogplay::frontend
